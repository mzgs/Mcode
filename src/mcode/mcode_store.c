#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_store.h"
#include "mcode_agent.h"
#include "mcode_git.h"
#include "app_log.h"
#include <yyjson.h>

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#else
#include <direct.h>
#include <sys/stat.h>
#include <windows.h>
#endif

void mcode_store_init(mcode_store *store) {
    if (!store) return;
    memset(store, 0, sizeof *store);
    store->sidebar_ratio = 0.21f;
    store->diff_ratio = 0.74f;
    store->right_split_ratio = 0.30f;
    store->terminal_ratio = 0.72f;
    store->show_sidebar = true;
    store->show_diff_panel = true;
    store->show_terminal_panel = false;
    store->diff_inline_mode = false;
    store->settled_expanded = false;
    store->changes_expanded = true;
    store->files_expanded = true;
}

void mcode_store_free(mcode_store *store) {
    if (!store) return;
    for (int i = 0; i < store->thread_count; ++i) {
        mcode_thread_free(&store->threads[i]);
    }
    free(store->threads);
    free(store->projects);
    memset(store, 0, sizeof *store);
}

mcode_project *mcode_store_find_project(mcode_store *store, const char *id) {
    if (!store || !id || !id[0]) return NULL;
    for (int i = 0; i < store->project_count; ++i) {
        if (strcmp(store->projects[i].id, id) == 0) return &store->projects[i];
    }
    return NULL;
}

mcode_project *mcode_store_find_project_by_path(mcode_store *store, const char *path) {
    if (!store || !path || !path[0]) return NULL;
    char norm[MCODE_PATH_MAX];
    mcode_normalize_path(norm, sizeof norm, path);
    if (!norm[0]) return NULL;
    for (int i = 0; i < store->project_count; ++i) {
        if (strcmp(store->projects[i].path, norm) == 0) return &store->projects[i];
    }
    return NULL;
}

static void derive_folder_name(const char *path, char *out, size_t cap) {
    if (!path || !path[0]) {
        snprintf(out, cap, "Project");
        return;
    }
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') --len;
    const char *slash = NULL;
    for (size_t i = len; i > 0; --i) {
        if (path[i - 1] == '/') { slash = path + i; break; }
    }
    if (!slash) slash = path;
    size_t n = (size_t)((path + len) - slash);
    if (n == 0) {
        snprintf(out, cap, "Project");
    } else {
        snprintf(out, cap, "%.*s", (int)n, slash);
    }
}

static void add_default_quick_actions(mcode_project *p) {
    if (!p || p->action_count > 0) return;
    char probe[MCODE_PATH_MAX + 64];
    FILE *f = NULL;

    snprintf(probe, sizeof probe, "%s/CMakeLists.txt", p->path);
    if ((f = fopen(probe, "rb")) != NULL) {
        fclose(f);
        snprintf(p->actions[p->action_count].name, 64, "Build");
        snprintf(p->actions[p->action_count].command, MCODE_CMD_MAX, "cmake --build build --parallel");
        p->action_count++;
        snprintf(p->actions[p->action_count].name, 64, "Test");
        snprintf(p->actions[p->action_count].command, MCODE_CMD_MAX, "ctest --test-dir build --output-on-failure");
        p->action_count++;
        return;
    }

    snprintf(probe, sizeof probe, "%s/package.json", p->path);
    if ((f = fopen(probe, "rb")) != NULL) {
        fclose(f);
        snprintf(p->actions[p->action_count].name, 64, "Dev");
        snprintf(p->actions[p->action_count].command, MCODE_CMD_MAX, "npm run dev");
        p->action_count++;
        snprintf(p->actions[p->action_count].name, 64, "Test");
        snprintf(p->actions[p->action_count].command, MCODE_CMD_MAX, "npm test");
        p->action_count++;
        snprintf(p->actions[p->action_count].name, 64, "Build");
        snprintf(p->actions[p->action_count].command, MCODE_CMD_MAX, "npm run build");
        p->action_count++;
        return;
    }

    snprintf(probe, sizeof probe, "%s/Cargo.toml", p->path);
    if ((f = fopen(probe, "rb")) != NULL) {
        fclose(f);
        snprintf(p->actions[p->action_count].name, 64, "Check");
        snprintf(p->actions[p->action_count].command, MCODE_CMD_MAX, "cargo check");
        p->action_count++;
        snprintf(p->actions[p->action_count].name, 64, "Test");
        snprintf(p->actions[p->action_count].command, MCODE_CMD_MAX, "cargo test");
        p->action_count++;
        return;
    }

    snprintf(p->actions[p->action_count].name, 64, "Status");
    snprintf(p->actions[p->action_count].command, MCODE_CMD_MAX, "git status -sb");
    p->action_count++;
}

mcode_project *mcode_store_move_project_to_top(mcode_store *store, const char *id) {
    if (!store || !id || !id[0]) return NULL;
    int idx = -1;
    for (int i = 0; i < store->project_count; ++i) {
        if (strcmp(store->projects[i].id, id) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) return NULL;
    if (idx > 0) {
        mcode_project tmp = store->projects[idx];
        memmove(&store->projects[1], &store->projects[0],
                (size_t)idx * sizeof store->projects[0]);
        store->projects[0] = tmp;
    }
    return &store->projects[0];
}

mcode_project *mcode_store_add_project(mcode_store *store, const char *path, const char *name) {
    if (!store || !path || !path[0]) return NULL;
    char norm_path[MCODE_PATH_MAX];
    mcode_normalize_path(norm_path, sizeof norm_path, path);
    if (!norm_path[0]) return NULL;
    mcode_project *existing = mcode_store_find_project_by_path(store, norm_path);
    if (existing) {
        char existing_id[MCODE_ID_MAX];
        snprintf(existing_id, sizeof existing_id, "%s", existing->id);
        return mcode_store_move_project_to_top(store, existing_id);
    }

    if (store->project_count >= store->project_cap) {
        int new_cap = store->project_cap ? store->project_cap * 2 : 8;
        mcode_project *grown = realloc(store->projects, (size_t)new_cap * sizeof *grown);
        if (!grown) return NULL;
        store->projects = grown;
        store->project_cap = new_cap;
    }

    if (store->project_count > 0) {
        memmove(&store->projects[1], &store->projects[0],
                (size_t)store->project_count * sizeof store->projects[0]);
    }
    store->project_count++;

    mcode_project *p = &store->projects[0];
    memset(p, 0, sizeof *p);
    mcode_gen_id(p->id, sizeof p->id, "proj");
    snprintf(p->path, sizeof p->path, "%s", norm_path);
    if (name && name[0]) {
        snprintf(p->name, sizeof p->name, "%s", name);
    } else {
        derive_folder_name(norm_path, p->name, sizeof p->name);
    }
    mcode_git_inspect_repo(p->path, &p->is_git_repo,
                           p->default_branch, sizeof p->default_branch,
                           p->remote_url, sizeof p->remote_url);
    add_default_quick_actions(p);
    return p;
}

bool mcode_store_remove_project(mcode_store *store, const char *id) {
    if (!store || !id || !id[0]) return false;
    int idx = -1;
    for (int i = 0; i < store->project_count; ++i) {
        if (strcmp(store->projects[i].id, id) == 0) { idx = i; break; }
    }
    if (idx < 0) return false;
    if (idx + 1 < store->project_count) {
        memmove(&store->projects[idx], &store->projects[idx + 1],
                (size_t)(store->project_count - idx - 1) * sizeof store->projects[0]);
    }
    store->project_count--;
    if (strcmp(store->selected_project_id, id) == 0) store->selected_project_id[0] = '\0';
    return true;
}

mcode_thread *mcode_store_find_thread(mcode_store *store, const char *id) {
    if (!store || !id || !id[0]) return NULL;
    for (int i = 0; i < store->thread_count; ++i) {
        if (strcmp(store->threads[i].id, id) == 0) return &store->threads[i];
    }
    return NULL;
}

mcode_thread *mcode_store_selected_thread(mcode_store *store) {
    if (!store) return NULL;
    return mcode_store_find_thread(store, store->selected_thread_id);
}

mcode_thread *mcode_store_add_thread(mcode_store *store, const mcode_project *proj,
                                     const char *title, app_agent_kind agent,
                                     const char *model, bool auto_approve,
                                     const char *workdir, const char *branch) {
    if (!store) return NULL;
    if (store->thread_count >= store->thread_cap) {
        int new_cap = store->thread_cap ? store->thread_cap * 2 : 16;
        mcode_thread *grown = realloc(store->threads, (size_t)new_cap * sizeof *grown);
        if (!grown) return NULL;
        store->threads = grown;
        store->thread_cap = new_cap;
    }

    mcode_thread *t = &store->threads[store->thread_count++];
    memset(t, 0, sizeof *t);
    mcode_gen_id(t->id, sizeof t->id, "thr");
    if (proj) snprintf(t->project_id, sizeof t->project_id, "%s", proj->id);
    snprintf(t->title, sizeof t->title, "%s", (title && title[0]) ? title : "New thread");
    t->agent = agent;
    if (model && model[0]) snprintf(t->model, sizeof t->model, "%s", model);
    t->auto_approve = auto_approve;
    t->perm_mode = auto_approve ? MCODE_PERM_FULL_ACCESS : MCODE_PERM_ACCEPT_EDITS;
    if (workdir && workdir[0]) mcode_normalize_path(t->workdir, sizeof t->workdir, workdir);
    else if (proj) mcode_normalize_path(t->workdir, sizeof t->workdir, proj->path);
    if (branch && branch[0]) snprintf(t->branch, sizeof t->branch, "%s", branch);
    else if (proj) snprintf(t->branch, sizeof t->branch, "%s", proj->default_branch);
    t->state = MCODE_THREAD_ACTIVE;
    t->created_at = mcode_now_epoch();
    t->updated_at = t->created_at;
    t->selected_diff_file = -1;
    snprintf(store->selected_thread_id, sizeof store->selected_thread_id, "%s", t->id);
    return t;
}

bool mcode_store_remove_thread(mcode_store *store, const char *id) {
    if (!store || !id || !id[0]) return false;
    int idx = -1;
    for (int i = 0; i < store->thread_count; ++i) {
        if (strcmp(store->threads[i].id, id) == 0) { idx = i; break; }
    }
    if (idx < 0) return false;
    mcode_thread_free(&store->threads[idx]);
    if (idx + 1 < store->thread_count) {
        memmove(&store->threads[idx], &store->threads[idx + 1],
                (size_t)(store->thread_count - idx - 1) * sizeof store->threads[0]);
    }
    store->thread_count--;
    if (strcmp(store->selected_thread_id, id) == 0) {
        if (store->thread_count > 0) {
            int next = idx < store->thread_count ? idx : store->thread_count - 1;
            snprintf(store->selected_thread_id, sizeof store->selected_thread_id, "%s",
                     store->threads[next].id);
        } else {
            store->selected_thread_id[0] = '\0';
        }
    }
    return true;
}

static const char *jstr_or(yyjson_val *obj, const char *key, const char *fallback) {
    yyjson_val *v = yyjson_is_obj(obj) ? yyjson_obj_get(obj, key) : NULL;
    return yyjson_is_str(v) ? yyjson_get_str(v) : fallback;
}

static bool jbool_or(yyjson_val *obj, const char *key, bool fallback) {
    yyjson_val *v = yyjson_is_obj(obj) ? yyjson_obj_get(obj, key) : NULL;
    return yyjson_is_bool(v) ? yyjson_get_bool(v) : fallback;
}

static int jint_or(yyjson_val *obj, const char *key, int fallback) {
    yyjson_val *v = yyjson_is_obj(obj) ? yyjson_obj_get(obj, key) : NULL;
    return yyjson_is_num(v) ? (int)yyjson_get_num(v) : fallback;
}

static double jnum_or(yyjson_val *obj, const char *key, double fallback) {
    yyjson_val *v = yyjson_is_obj(obj) ? yyjson_obj_get(obj, key) : NULL;
    return yyjson_is_num(v) ? yyjson_get_num(v) : fallback;
}

static const char *tone_to_str(cui_tone tone) {
    switch (tone) {
        case CUI_TONE_INFO:    return "info";
        case CUI_TONE_SUCCESS: return "success";
        case CUI_TONE_WARNING: return "warning";
        case CUI_TONE_DANGER:  return "danger";
        case CUI_TONE_VIOLET:  return "violet";
        case CUI_TONE_TEAL:    return "teal";
        case CUI_TONE_ROSE:    return "rose";
        case CUI_TONE_ACCENT:  return "accent";
        case CUI_TONE_NEUTRAL:
        default:               return "neutral";
    }
}

static cui_tone tone_from_json(yyjson_val *obj, const char *key, cui_tone fallback) {
    yyjson_val *v = yyjson_is_obj(obj) ? yyjson_obj_get(obj, key) : NULL;
    if (!v) return fallback;
    if (yyjson_is_str(v)) {
        const char *s = yyjson_get_str(v);
        if (!s) return fallback;
        if (strcmp(s, "info") == 0)    return CUI_TONE_INFO;
        if (strcmp(s, "success") == 0) return CUI_TONE_SUCCESS;
        if (strcmp(s, "warning") == 0) return CUI_TONE_WARNING;
        if (strcmp(s, "danger") == 0)  return CUI_TONE_DANGER;
        if (strcmp(s, "violet") == 0)  return CUI_TONE_VIOLET;
        if (strcmp(s, "teal") == 0)    return CUI_TONE_TEAL;
        if (strcmp(s, "rose") == 0)    return CUI_TONE_ROSE;
        if (strcmp(s, "accent") == 0)  return CUI_TONE_ACCENT;
        if (strcmp(s, "neutral") == 0) return CUI_TONE_NEUTRAL;
        return fallback;
    }
    if (yyjson_is_num(v)) {
        int nt = (int)yyjson_get_num(v);
        if (nt >= (int)CUI_TONE_NEUTRAL && nt <= (int)CUI_TONE_ACCENT) {
            return (cui_tone)nt;
        }
    }
    return fallback;
}

static bool write_json_atomic(const char *path, yyjson_mut_doc *doc) {
    if (!path || !path[0] || !doc) return false;
    bool ok = false;
#ifdef _WIN32
    char tmp[MCODE_PATH_MAX + 64];
    int n = snprintf(tmp, sizeof tmp, "%s.tmp.%lu", path, (unsigned long)GetCurrentProcessId());
    if (n > 0 && (size_t)n < sizeof tmp) {
        FILE *f = fopen(tmp, "wb");
        if (f) {
            ok = yyjson_mut_write_fp(f, doc, YYJSON_WRITE_PRETTY_TWO_SPACES, NULL, NULL);
            if (fclose(f) != 0) ok = false;
            if (ok && !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                ok = false;
            }
            if (!ok) (void)remove(tmp);
        }
    }
#else
    char tmp[MCODE_PATH_MAX + 32];
    int n = snprintf(tmp, sizeof tmp, "%s.XXXXXX", path);
    if (n > 0 && (size_t)n < sizeof tmp) {
        int fd = mkstemp(tmp);
        if (fd >= 0) {
            FILE *f = fdopen(fd, "wb");
            if (!f) {
                close(fd);
                unlink(tmp);
            } else {
                ok = yyjson_mut_write_fp(f, doc, YYJSON_WRITE_PRETTY_TWO_SPACES, NULL, NULL);
                if (fclose(f) != 0) ok = false;
                if (ok && rename(tmp, path) != 0) {
                    ok = false;
                    unlink(tmp);
                } else if (!ok) {
                    unlink(tmp);
                }
            }
        }
    }
#endif
    return ok;
}

static bool build_threads_dir(const char *state_path, bool create, char *out, size_t cap) {
    if (!state_path || !state_path[0] || !out || cap == 0) return false;
    out[0] = '\0';
    const char *slash = strrchr(state_path, '/');
    const char *bslash = strrchr(state_path, '\\');
    const char *sep = (bslash && (!slash || bslash > slash)) ? bslash : slash;
    int n = 0;
    if (sep && sep > state_path) {
        n = snprintf(out, cap, "%.*s/threads", (int)(sep - state_path), state_path);
    } else {
        n = snprintf(out, cap, "threads");
    }
    if (n <= 0 || (size_t)n >= cap) return false;
    if (create) {
#ifdef _WIN32
        (void)_mkdir(out);
#else
        (void)mkdir(out, 0700);
#endif
    }
    return true;
}

static bool build_thread_file_path(const char *state_path, const char *thread_id,
                                   bool create_dir, char *out, size_t cap) {
    if (!thread_id || !thread_id[0] || !out || cap == 0) return false;
    /* Reject path separators in thread_id */
    for (const char *p = thread_id; *p; ++p) {
        if (*p == '/' || *p == '\\' || *p == '.') return false;
    }
    char dir[MCODE_PATH_MAX];
    if (!build_threads_dir(state_path, create_dir, dir, sizeof dir)) return false;
    int n = snprintf(out, cap, "%s/%s.json", dir, thread_id);
    return n > 0 && (size_t)n < cap;
}

static void load_image_list_from_json(mcode_image_list *dst, yyjson_val *arr) {
    if (!dst || !yyjson_is_arr(arr)) return;
    size_t ii, imax;
    yyjson_val *iv;
    yyjson_arr_foreach(arr, ii, imax, iv) {
        if (yyjson_is_str(iv)) {
            const char *p = yyjson_get_str(iv);
            if (p && p[0]) mcode_image_list_add(dst, p);
        }
    }
}

static yyjson_mut_val *serialize_image_list_json(yyjson_mut_doc *doc, const mcode_image_list *list) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    for (int i = 0; i < list->count; ++i) {
        if (list->items[i] && list->items[i][0]) {
            yyjson_mut_arr_add_str(doc, arr, list->items[i]);
        }
    }
    return arr;
}

static void load_turns_from_arr(mcode_thread *t, yyjson_val *turns) {
    if (!t || !yyjson_is_arr(turns)) return;
    size_t ti, tmax;
    yyjson_val *trv;
    yyjson_arr_foreach(turns, ti, tmax, trv) {
        if (!yyjson_is_obj(trv)) continue;
        mcode_turn *turn = mcode_thread_add_turn(t, jstr_or(trv, "prompt", ""));
        if (!turn) break;
        load_image_list_from_json(&turn->prompt_images, yyjson_obj_get(trv, "prompt_images"));
        turn->created_at = (int64_t)jnum_or(trv, "created_at", 0);
        turn->duration_sec = (float)jnum_or(trv, "duration_sec", 0.0);
        turn->failed = jbool_or(trv, "failed", false);
        turn->steered = jbool_or(trv, "steered", false);
        turn->input_tokens = (int64_t)jnum_or(trv, "input_tokens", 0.0);
        turn->output_tokens = (int64_t)jnum_or(trv, "output_tokens", 0.0);
        turn->cached_tokens = (int64_t)jnum_or(trv, "cached_tokens", 0.0);
        turn->context_tokens = (int64_t)jnum_or(trv, "context_tokens", 0.0);
        turn->context_window = (int64_t)jnum_or(trv, "context_window", 0.0);
        turn->cost_usd = jnum_or(trv, "cost_usd", 0.0);
        snprintf(turn->checkpoint_tree, sizeof turn->checkpoint_tree, "%s",
                 jstr_or(trv, "checkpoint_tree", ""));

        yyjson_val *blocks = yyjson_obj_get(trv, "blocks");
        if (yyjson_is_arr(blocks)) {
            size_t bi, bmax;
            yyjson_val *bv;
            yyjson_arr_foreach(blocks, bi, bmax, bv) {
                if (!yyjson_is_obj(bv)) continue;
                int bk = jint_or(bv, "kind", MCODE_BLOCK_TEXT);
                if (bk < MCODE_BLOCK_TEXT || bk > MCODE_BLOCK_NOTICE) bk = MCODE_BLOCK_TEXT;
                mcode_block *b = mcode_turn_add_block(turn, (mcode_block_kind)bk);
                if (!b) break;
                mcode_str_set(&b->text, jstr_or(bv, "text", ""));
                snprintf(b->tool_id, sizeof b->tool_id, "%s", jstr_or(bv, "tool_id", ""));
                snprintf(b->tool_name, sizeof b->tool_name, "%s", jstr_or(bv, "tool_name", ""));
                snprintf(b->tool_detail, sizeof b->tool_detail, "%s", jstr_or(bv, "tool_detail", ""));
                snprintf(b->image_path, sizeof b->image_path, "%s", jstr_or(bv, "image_path", ""));
                load_image_list_from_json(&b->images, yyjson_obj_get(bv, "images"));
                b->notice_tone = tone_from_json(bv, "notice_tone", CUI_TONE_NEUTRAL);
                mcode_str_set(&b->input, jstr_or(bv, "input", ""));
                mcode_str_set(&b->output, jstr_or(bv, "output", ""));
                int bs = jint_or(bv, "status", CUI_TASK_DONE);
                if (bs < CUI_TASK_PENDING || bs > CUI_TASK_SKIPPED) bs = CUI_TASK_DONE;
                b->status = (cui_task_status)bs;
                if (b->kind == MCODE_BLOCK_TOOL && b->status == CUI_TASK_FAILED &&
                    mcode_tool_is_benign_probe_failure(b->tool_name,
                                                       mcode_str_cstr(&b->input),
                                                       mcode_str_cstr(&b->output),
                                                       -1)) {
                    b->status = CUI_TASK_DONE;
                }
                b->duration_sec = (float)jnum_or(bv, "duration_sec", 0.0);
            }
        }

        snprintf(turn->plan_title, sizeof turn->plan_title, "%s",
                 jstr_or(trv, "plan_title", ""));
        yyjson_val *psteps = yyjson_obj_get(trv, "plan_steps");
        if (yyjson_is_arr(psteps)) {
            size_t pn = yyjson_arr_size(psteps);
            if (pn > MCODE_MAX_PLAN_STEPS) pn = MCODE_MAX_PLAN_STEPS;
            if (pn > 0) {
                turn->plan_steps = calloc(pn, sizeof *turn->plan_steps);
                if (turn->plan_steps) {
                    size_t pi, pmax;
                    yyjson_val *pv;
                    int cnt = 0;
                    yyjson_arr_foreach(psteps, pi, pmax, pv) {
                        if (cnt >= (int)pn || !yyjson_is_obj(pv)) continue;
                        const char *stitle = jstr_or(pv, "title", "");
                        if (!stitle[0]) continue;
                        snprintf(turn->plan_steps[cnt].title,
                                 sizeof turn->plan_steps[cnt].title, "%s", stitle);
                        snprintf(turn->plan_steps[cnt].detail,
                                 sizeof turn->plan_steps[cnt].detail, "%s",
                                 jstr_or(pv, "detail", ""));
                        int ps = jint_or(pv, "status", CUI_TASK_PENDING);
                        if (ps < CUI_TASK_PENDING || ps > CUI_TASK_SKIPPED) ps = CUI_TASK_PENDING;
                        turn->plan_steps[cnt].status = (cui_task_status)ps;
                        ++cnt;
                    }
                    turn->plan_step_count = cnt;
                }
            }
        }
    }
}

static yyjson_mut_val *serialize_turns_arr(yyjson_mut_doc *doc, const mcode_thread *t) {
    yyjson_mut_val *turns = yyjson_mut_arr(doc);
    for (int ti = 0; ti < t->turn_count; ++ti) {
        const mcode_turn *tr = &t->turns[ti];
        yyjson_mut_val *tro = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, tro, "prompt", mcode_str_cstr(&tr->prompt));
        if (tr->prompt_images.count > 0) {
            yyjson_mut_obj_add_val(doc, tro, "prompt_images",
                                   serialize_image_list_json(doc, &tr->prompt_images));
        }
        yyjson_mut_obj_add_sint(doc, tro, "created_at", tr->created_at);
        yyjson_mut_obj_add_real(doc, tro, "duration_sec", tr->duration_sec);
        yyjson_mut_obj_add_bool(doc, tro, "failed", tr->failed);
        if (tr->steered) yyjson_mut_obj_add_bool(doc, tro, "steered", true);
        yyjson_mut_obj_add_sint(doc, tro, "input_tokens", tr->input_tokens);
        yyjson_mut_obj_add_sint(doc, tro, "output_tokens", tr->output_tokens);
        if (tr->cached_tokens > 0) yyjson_mut_obj_add_sint(doc, tro, "cached_tokens", tr->cached_tokens);
        if (tr->context_tokens > 0) yyjson_mut_obj_add_sint(doc, tro, "context_tokens", tr->context_tokens);
        if (tr->context_window > 0) yyjson_mut_obj_add_sint(doc, tro, "context_window", tr->context_window);
        yyjson_mut_obj_add_real(doc, tro, "cost_usd", tr->cost_usd);
        if (tr->checkpoint_tree[0]) {
            yyjson_mut_obj_add_str(doc, tro, "checkpoint_tree", tr->checkpoint_tree);
        }

        yyjson_mut_val *blocks = yyjson_mut_arr(doc);
        for (int bi = 0; bi < tr->block_count; ++bi) {
            const mcode_block *b = &tr->blocks[bi];
            yyjson_mut_val *bo = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_int(doc, bo, "kind", (int)b->kind);
            yyjson_mut_obj_add_str(doc, bo, "text", mcode_str_cstr(&b->text));
            if (b->kind == MCODE_BLOCK_TOOL) {
                yyjson_mut_obj_add_str(doc, bo, "tool_id", b->tool_id);
                yyjson_mut_obj_add_str(doc, bo, "tool_name", b->tool_name);
                yyjson_mut_obj_add_str(doc, bo, "tool_detail", b->tool_detail);
                yyjson_mut_obj_add_str(doc, bo, "input", mcode_str_cstr(&b->input));
                yyjson_mut_obj_add_str(doc, bo, "output", mcode_str_cstr(&b->output));
                yyjson_mut_obj_add_int(doc, bo, "status", (int)b->status);
            } else if (b->kind == MCODE_BLOCK_IMAGE && b->image_path[0]) {
                yyjson_mut_obj_add_str(doc, bo, "image_path", b->image_path);
            } else if (b->kind == MCODE_BLOCK_STEER && b->images.count > 0) {
                yyjson_mut_obj_add_val(doc, bo, "images", serialize_image_list_json(doc, &b->images));
            } else if (b->kind == MCODE_BLOCK_NOTICE) {
                yyjson_mut_obj_add_str(doc, bo, "notice_tone", tone_to_str(b->notice_tone));
            }
            yyjson_mut_obj_add_real(doc, bo, "duration_sec", b->duration_sec);
            yyjson_mut_arr_append(blocks, bo);
        }
        yyjson_mut_obj_add_val(doc, tro, "blocks", blocks);
        if (tr->plan_step_count > 0 && tr->plan_steps) {
            if (tr->plan_title[0]) {
                yyjson_mut_obj_add_str(doc, tro, "plan_title", tr->plan_title);
            }
            yyjson_mut_val *parr = yyjson_mut_arr(doc);
            for (int pi = 0; pi < tr->plan_step_count; ++pi) {
                yyjson_mut_val *po = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_str(doc, po, "title", tr->plan_steps[pi].title);
                if (tr->plan_steps[pi].detail[0]) {
                    yyjson_mut_obj_add_str(doc, po, "detail", tr->plan_steps[pi].detail);
                }
                yyjson_mut_obj_add_int(doc, po, "status", (int)tr->plan_steps[pi].status);
                yyjson_mut_arr_append(parr, po);
            }
            yyjson_mut_obj_add_val(doc, tro, "plan_steps", parr);
        }
        yyjson_mut_arr_append(turns, tro);
    }
    return turns;
}

static bool save_thread_turns_file(const char *state_path, const mcode_thread *t) {
    char tpath[MCODE_PATH_MAX];
    if (!build_thread_file_path(state_path, t->id, true, tpath, sizeof tpath)) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_int(doc, root, "version", 1);
    yyjson_mut_obj_add_str(doc, root, "id", t->id);
    yyjson_mut_obj_add_val(doc, root, "turns", serialize_turns_arr(doc, t));
    bool ok = write_json_atomic(tpath, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

static void load_thread_turns_file(const char *state_path, mcode_thread *t) {
    char tpath[MCODE_PATH_MAX];
    if (!build_thread_file_path(state_path, t->id, false, tpath, sizeof tpath)) return;
    FILE *f = fopen(tpath, "rb");
    if (!f) return;
    yyjson_doc *doc = yyjson_read_fp(f, YYJSON_READ_ALLOW_BOM, NULL, NULL);
    fclose(f);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (yyjson_is_obj(root)) {
        load_turns_from_arr(t, yyjson_obj_get(root, "turns"));
    }
    yyjson_doc_free(doc);
}

void mcode_store_delete_thread_file(const char *state_path, const char *thread_id) {
    char tpath[MCODE_PATH_MAX];
    if (build_thread_file_path(state_path, thread_id, false, tpath, sizeof tpath)) {
        (void)remove(tpath);
    }
}

bool mcode_store_load(mcode_store *store, const char *path) {
    if (!store || !path || !path[0]) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    yyjson_doc *doc = yyjson_read_fp(f, YYJSON_READ_ALLOW_BOM, NULL, NULL);
    fclose(f);
    if (!doc) return false;

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return false;
    }

    mcode_store_free(store);
    mcode_store_init(store);

    snprintf(store->selected_project_id, sizeof store->selected_project_id, "%s",
             jstr_or(root, "selected_project_id", ""));
    snprintf(store->selected_thread_id, sizeof store->selected_thread_id, "%s",
             jstr_or(root, "selected_thread_id", ""));
    mcode_normalize_path(store->default_project_dir, sizeof store->default_project_dir,
                         jstr_or(root, "default_project_dir", ""));

    yyjson_val *layout = yyjson_obj_get(root, "layout");
    if (yyjson_is_obj(layout)) {
        float sr = (float)jnum_or(layout, "sidebar_ratio", store->sidebar_ratio);
        float dr = (float)jnum_or(layout, "diff_ratio", store->diff_ratio);
        float rsr = (float)jnum_or(layout, "right_split_ratio", store->right_split_ratio);
        float tr = (float)jnum_or(layout, "terminal_ratio", store->terminal_ratio);
        if (sr >= 0.10f && sr <= 0.45f) store->sidebar_ratio = sr;
        if (dr >= 0.30f && dr <= 0.88f) store->diff_ratio = dr;
        if (rsr >= 0.12f && rsr <= 0.88f) store->right_split_ratio = rsr;
        if (tr >= 0.35f && tr <= 0.88f) store->terminal_ratio = tr;
        store->show_sidebar = jbool_or(layout, "show_sidebar", store->show_sidebar);
        store->show_diff_panel = jbool_or(layout, "show_diff_panel", store->show_diff_panel);
        store->show_terminal_panel = jbool_or(layout, "show_terminal_panel", store->show_terminal_panel);
        store->diff_inline_mode = jbool_or(layout, "diff_inline_mode", store->diff_inline_mode);
        store->settled_expanded = jbool_or(layout, "settled_expanded", store->settled_expanded);
        store->changes_expanded = jbool_or(layout, "changes_expanded", store->changes_expanded);
        store->files_expanded = jbool_or(layout, "files_expanded", store->files_expanded);
    }

    yyjson_val *projects = yyjson_obj_get(root, "projects");
    if (yyjson_is_arr(projects)) {
        size_t i, max;
        yyjson_val *pv;
        yyjson_arr_foreach(projects, i, max, pv) {
            if (!yyjson_is_obj(pv)) continue;
            const char *ppath = jstr_or(pv, "path", "");
            if (!ppath[0]) continue;
            if (store->project_count >= store->project_cap) {
                int nc = store->project_cap ? store->project_cap * 2 : 8;
                mcode_project *grown = realloc(store->projects, (size_t)nc * sizeof *grown);
                if (!grown) break;
                store->projects = grown;
                store->project_cap = nc;
            }
            mcode_project *p = &store->projects[store->project_count++];
            memset(p, 0, sizeof *p);
            snprintf(p->id, sizeof p->id, "%s", jstr_or(pv, "id", ""));
            if (!p->id[0]) mcode_gen_id(p->id, sizeof p->id, "proj");
            snprintf(p->name, sizeof p->name, "%s", jstr_or(pv, "name", "Project"));
            mcode_normalize_path(p->path, sizeof p->path, ppath);
            snprintf(p->default_branch, sizeof p->default_branch, "%s", jstr_or(pv, "default_branch", ""));
            snprintf(p->remote_url, sizeof p->remote_url, "%s", jstr_or(pv, "remote_url", ""));
            p->is_git_repo = jbool_or(pv, "is_git_repo", false);
            p->collapsed = jbool_or(pv, "collapsed", false);
            snprintf(p->custom_instructions, sizeof p->custom_instructions, "%s",
                     jstr_or(pv, "custom_instructions", ""));
            snprintf(p->env_vars, sizeof p->env_vars, "%s", jstr_or(pv, "env_vars", ""));
            snprintf(p->mcp_config_path, sizeof p->mcp_config_path, "%s",
                     jstr_or(pv, "mcp_config_path", ""));

            yyjson_val *acts = yyjson_obj_get(pv, "actions");
            if (yyjson_is_arr(acts)) {
                size_t j, jmax;
                yyjson_val *av;
                yyjson_arr_foreach(acts, j, jmax, av) {
                    if (p->action_count >= MCODE_MAX_QUICK_ACTIONS || !yyjson_is_obj(av)) break;
                    mcode_quick_action *a = &p->actions[p->action_count++];
                    snprintf(a->name, sizeof a->name, "%s", jstr_or(av, "name", "Action"));
                    snprintf(a->command, sizeof a->command, "%s", jstr_or(av, "command", ""));
                }
            }
        }
    }

    yyjson_val *threads = yyjson_obj_get(root, "threads");
    if (yyjson_is_arr(threads)) {
        size_t i, max;
        yyjson_val *tv;
        yyjson_arr_foreach(threads, i, max, tv) {
            if (!yyjson_is_obj(tv)) continue;
            if (store->thread_count >= store->thread_cap) {
                int nc = store->thread_cap ? store->thread_cap * 2 : 16;
                mcode_thread *grown = realloc(store->threads, (size_t)nc * sizeof *grown);
                if (!grown) break;
                store->threads = grown;
                store->thread_cap = nc;
            }
            mcode_thread *t = &store->threads[store->thread_count++];
            memset(t, 0, sizeof *t);
            snprintf(t->id, sizeof t->id, "%s", jstr_or(tv, "id", ""));
            if (!t->id[0]) mcode_gen_id(t->id, sizeof t->id, "thr");
            snprintf(t->project_id, sizeof t->project_id, "%s", jstr_or(tv, "project_id", ""));
            snprintf(t->title, sizeof t->title, "%s", jstr_or(tv, "title", "Thread"));
            int ag = jint_or(tv, "agent", APP_AGENT_CLAUDE);
            if (ag < 0 || ag >= APP_AGENT_COUNT) ag = APP_AGENT_CLAUDE;
            t->agent = (app_agent_kind)ag;
            snprintf(t->model, sizeof t->model, "%s", jstr_or(tv, "model", ""));
            snprintf(t->reasoning_effort, sizeof t->reasoning_effort, "%s",
                     jstr_or(tv, "reasoning_effort", ""));
            const char *spd = jstr_or(tv, "speed_mode", "");
            if (strcmp(spd, "fast") == 0) t->speed_mode = MCODE_SPEED_FAST;
            else if (strcmp(spd, "standard") == 0) t->speed_mode = MCODE_SPEED_STANDARD;
            else t->speed_mode = MCODE_SPEED_DEFAULT;
            t->auto_approve = jbool_or(tv, "auto_approve", false);
            const char *pm = jstr_or(tv, "permission_mode", "");
            if (strcmp(pm, "supervised") == 0) {
                t->perm_mode = MCODE_PERM_SUPERVISED;
                t->auto_approve = false;
            } else if (strcmp(pm, "accept_edits") == 0) {
                t->perm_mode = MCODE_PERM_ACCEPT_EDITS;
                t->auto_approve = false;
            } else if (strcmp(pm, "full_access") == 0) {
                t->perm_mode = MCODE_PERM_FULL_ACCESS;
                t->auto_approve = true;
            } else if (strcmp(pm, "plan") == 0) {
                t->perm_mode = MCODE_PERM_PLAN;
                t->auto_approve = false;
            } else {
                t->perm_mode = t->auto_approve ? MCODE_PERM_FULL_ACCESS : MCODE_PERM_ACCEPT_EDITS;
            }
            mcode_normalize_path(t->workdir, sizeof t->workdir, jstr_or(tv, "workdir", ""));
            snprintf(t->branch, sizeof t->branch, "%s", jstr_or(tv, "branch", ""));
            t->is_worktree = jbool_or(tv, "is_worktree", false);
            mcode_normalize_path(t->worktree_base, sizeof t->worktree_base,
                                 jstr_or(tv, "worktree_base", ""));
            snprintf(t->session_id, sizeof t->session_id, "%s", jstr_or(tv, "session_id", ""));
            int st = jint_or(tv, "state", MCODE_THREAD_ACTIVE);
            if (st < MCODE_THREAD_ACTIVE || st > MCODE_THREAD_SETTLED) st = MCODE_THREAD_ACTIVE;
            t->state = (mcode_thread_state)st;
            t->created_at = (int64_t)jnum_or(tv, "created_at", 0);
            t->updated_at = (int64_t)jnum_or(tv, "updated_at", 0);
            t->selected_diff_file = -1;
            yyjson_val *sy_val = yyjson_obj_get(tv, "scroll_y");
            if (yyjson_is_num(sy_val)) {
                double sy = yyjson_get_num(sy_val);
                if (isfinite(sy) && sy >= 0.0) {
                    t->scroll_y = (float)sy;
                    t->has_scroll_y = true;
                }
            }
            t->scroll_at_bottom = jbool_or(tv, "scroll_at_bottom", false);
            if (t->scroll_at_bottom) {
                t->has_scroll_y = true;
            }

            yyjson_val *turns = yyjson_obj_get(tv, "turns");
            if (yyjson_is_arr(turns)) {
                /* Legacy v1 inline turns: load and mark dirty to migrate to per-thread file. */
                load_turns_from_arr(t, turns);
                t->turns_dirty = true;
            } else {
                load_thread_turns_file(path, t);
                t->turns_dirty = false;
            }

            yyjson_val *qmsgs = yyjson_obj_get(tv, "queued_messages");
            if (yyjson_is_arr(qmsgs)) {
                size_t qi, qmax;
                yyjson_val *qv;
                yyjson_arr_foreach(qmsgs, qi, qmax, qv) {
                    if (!yyjson_is_obj(qv)) continue;
                    const char *qtxt = jstr_or(qv, "text", "");
                    mcode_image_list qimgs;
                    mcode_image_list_init(&qimgs);
                    load_image_list_from_json(&qimgs, yyjson_obj_get(qv, "images"));
                    if (!qtxt[0] && qimgs.count == 0) {
                        mcode_image_list_free(&qimgs);
                        continue;
                    }
                    mcode_queued_msg *qm = mcode_thread_queue_push_ex(
                        t, qtxt, (const char *const *)qimgs.items, qimgs.count);
                    mcode_image_list_free(&qimgs);
                    if (!qm) break;
                    const char *qid = jstr_or(qv, "id", "");
                    if (qid[0]) snprintf(qm->id, sizeof qm->id, "%s", qid);
                    int64_t qts = (int64_t)jnum_or(qv, "created_at", 0);
                    if (qts > 0) qm->created_at = qts;
                }
                if (t->queued_count > 0) {
                    /* Persisted queued messages stay paused until the user resumes or sends. */
                    t->queue_paused = true;
                }
            }
        }
    }

    yyjson_doc_free(doc);
    return true;
}

bool mcode_store_save(mcode_store *store, const char *path) {
    if (!store || !path || !path[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    const char *saved_sel_id = store->selected_thread_id;
    for (int i = 0; i < store->thread_count; ++i) {
        if (strcmp(store->threads[i].id, store->selected_thread_id) == 0) {
            if (store->threads[i].is_draft) {
                saved_sel_id = "";
                for (int j = store->thread_count - 1; j >= 0; --j) {
                    if (!store->threads[j].is_draft &&
                        strcmp(store->threads[j].project_id, store->threads[i].project_id) == 0) {
                        saved_sel_id = store->threads[j].id;
                        break;
                    }
                }
            }
            break;
        }
    }

    yyjson_mut_obj_add_int(doc, root, "version", 2);
    yyjson_mut_obj_add_str(doc, root, "selected_project_id", store->selected_project_id);
    yyjson_mut_obj_add_str(doc, root, "selected_thread_id", saved_sel_id);
    if (store->default_project_dir[0]) {
        yyjson_mut_obj_add_str(doc, root, "default_project_dir", store->default_project_dir);
    }

    yyjson_mut_val *layout = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_real(doc, layout, "sidebar_ratio", store->sidebar_ratio);
    yyjson_mut_obj_add_real(doc, layout, "diff_ratio", store->diff_ratio);
    yyjson_mut_obj_add_real(doc, layout, "right_split_ratio", store->right_split_ratio);
    yyjson_mut_obj_add_real(doc, layout, "terminal_ratio", store->terminal_ratio);
    yyjson_mut_obj_add_bool(doc, layout, "show_sidebar", store->show_sidebar);
    yyjson_mut_obj_add_bool(doc, layout, "show_diff_panel", store->show_diff_panel);
    yyjson_mut_obj_add_bool(doc, layout, "show_terminal_panel", store->show_terminal_panel);
    yyjson_mut_obj_add_bool(doc, layout, "diff_inline_mode", store->diff_inline_mode);
    yyjson_mut_obj_add_bool(doc, layout, "settled_expanded", store->settled_expanded);
    yyjson_mut_obj_add_bool(doc, layout, "changes_expanded", store->changes_expanded);
    yyjson_mut_obj_add_bool(doc, layout, "files_expanded", store->files_expanded);
    yyjson_mut_obj_add_val(doc, root, "layout", layout);

    yyjson_mut_val *projects = yyjson_mut_arr(doc);
    for (int i = 0; i < store->project_count; ++i) {
        const mcode_project *p = &store->projects[i];
        yyjson_mut_val *po = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, po, "id", p->id);
        yyjson_mut_obj_add_str(doc, po, "name", p->name);
        yyjson_mut_obj_add_str(doc, po, "path", p->path);
        yyjson_mut_obj_add_str(doc, po, "default_branch", p->default_branch);
        yyjson_mut_obj_add_str(doc, po, "remote_url", p->remote_url);
        yyjson_mut_obj_add_bool(doc, po, "is_git_repo", p->is_git_repo);
        yyjson_mut_obj_add_bool(doc, po, "collapsed", p->collapsed);
        if (p->custom_instructions[0]) {
            yyjson_mut_obj_add_str(doc, po, "custom_instructions", p->custom_instructions);
        }
        if (p->env_vars[0]) {
            yyjson_mut_obj_add_str(doc, po, "env_vars", p->env_vars);
        }
        if (p->mcp_config_path[0]) {
            yyjson_mut_obj_add_str(doc, po, "mcp_config_path", p->mcp_config_path);
        }

        yyjson_mut_val *acts = yyjson_mut_arr(doc);
        for (int j = 0; j < p->action_count; ++j) {
            yyjson_mut_val *ao = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, ao, "name", p->actions[j].name);
            yyjson_mut_obj_add_str(doc, ao, "command", p->actions[j].command);
            yyjson_mut_arr_append(acts, ao);
        }
        yyjson_mut_obj_add_val(doc, po, "actions", acts);
        yyjson_mut_arr_append(projects, po);
    }
    yyjson_mut_obj_add_val(doc, root, "projects", projects);

    yyjson_mut_val *threads = yyjson_mut_arr(doc);
    for (int i = 0; i < store->thread_count; ++i) {
        mcode_thread *t = &store->threads[i];
        if (t->is_draft) continue;

        /* Persist turns into per-thread file only when dirty or missing on disk. */
        bool need_thread_file = t->turns_dirty;
        if (!need_thread_file && t->turn_count > 0) {
            char tpath[MCODE_PATH_MAX];
            struct stat st;
            if (build_thread_file_path(path, t->id, false, tpath, sizeof tpath) &&
                stat(tpath, &st) != 0) {
                need_thread_file = true;
            }
        }
        if (need_thread_file) {
            if (!save_thread_turns_file(path, t)) {
                app_log_error("Could not save turns for thread %s; aborting state save", t->id);
                yyjson_mut_doc_free(doc);
                return false;
            }
            t->turns_dirty = false;
        }

        yyjson_mut_val *to = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, to, "id", t->id);
        yyjson_mut_obj_add_str(doc, to, "project_id", t->project_id);
        yyjson_mut_obj_add_str(doc, to, "title", t->title);
        yyjson_mut_obj_add_int(doc, to, "agent", (int)t->agent);
        yyjson_mut_obj_add_str(doc, to, "model", t->model);
        if (t->reasoning_effort[0]) {
            yyjson_mut_obj_add_str(doc, to, "reasoning_effort", t->reasoning_effort);
        }
        if (t->speed_mode == MCODE_SPEED_FAST) {
            yyjson_mut_obj_add_str(doc, to, "speed_mode", "fast");
        } else if (t->speed_mode == MCODE_SPEED_STANDARD) {
            yyjson_mut_obj_add_str(doc, to, "speed_mode", "standard");
        }
        yyjson_mut_obj_add_bool(doc, to, "auto_approve", t->perm_mode == MCODE_PERM_FULL_ACCESS);
        const char *pm_str = (t->perm_mode == MCODE_PERM_SUPERVISED) ? "supervised"
                           : (t->perm_mode == MCODE_PERM_FULL_ACCESS) ? "full_access"
                           : (t->perm_mode == MCODE_PERM_PLAN) ? "plan"
                           : "accept_edits";
        yyjson_mut_obj_add_str(doc, to, "permission_mode", pm_str);
        yyjson_mut_obj_add_str(doc, to, "workdir", t->workdir);
        yyjson_mut_obj_add_str(doc, to, "branch", t->branch);
        if (t->is_worktree) {
            yyjson_mut_obj_add_bool(doc, to, "is_worktree", true);
            if (t->worktree_base[0]) {
                yyjson_mut_obj_add_str(doc, to, "worktree_base", t->worktree_base);
            }
        }
        yyjson_mut_obj_add_str(doc, to, "session_id", t->session_id);
        yyjson_mut_obj_add_int(doc, to, "state", (int)t->state);
        yyjson_mut_obj_add_sint(doc, to, "created_at", t->created_at);
        yyjson_mut_obj_add_sint(doc, to, "updated_at", t->updated_at);
        if (t->has_scroll_y && isfinite(t->scroll_y) && t->scroll_y >= 0.0f) {
            yyjson_mut_obj_add_real(doc, to, "scroll_y", (double)t->scroll_y);
            if (t->scroll_at_bottom) {
                yyjson_mut_obj_add_bool(doc, to, "scroll_at_bottom", true);
            }
        }
        if (t->queued_count > 0) {
            yyjson_mut_val *qarr = yyjson_mut_arr(doc);
            for (int qi = 0; qi < t->queued_count; ++qi) {
                const mcode_queued_msg *qm = &t->queued_msgs[qi];
                yyjson_mut_val *qo = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_str(doc, qo, "id", qm->id);
                yyjson_mut_obj_add_str(doc, qo, "text", mcode_str_cstr(&qm->text));
                if (qm->images.count > 0) {
                    yyjson_mut_obj_add_val(doc, qo, "images", serialize_image_list_json(doc, &qm->images));
                }
                yyjson_mut_obj_add_sint(doc, qo, "created_at", qm->created_at);
                yyjson_mut_arr_append(qarr, qo);
            }
            yyjson_mut_obj_add_val(doc, to, "queued_messages", qarr);
        }
        yyjson_mut_arr_append(threads, to);
    }
    yyjson_mut_obj_add_val(doc, root, "threads", threads);

    bool ok = write_json_atomic(path, doc);
    yyjson_mut_doc_free(doc);
    if (!ok) app_log_error("Could not save Mcode state to %s", path);
    return ok;
}

mcode_thread *mcode_store_fork_thread(mcode_store *store, const mcode_thread *src,
                                      int max_turns, const char *title_override) {
    if (!store || !src) return NULL;
    /* Snapshot metadata before mcode_store_add_thread may realloc store->threads. */
    mcode_thread meta = *src;
    int copy_turns = src->turn_count;
    if (max_turns >= 0 && max_turns < copy_turns) copy_turns = max_turns;

    char title[MCODE_NAME_MAX];
    if (title_override && title_override[0]) snprintf(title, sizeof title, "%s", title_override);
    else snprintf(title, sizeof title, "%.140s (Fork)", meta.title[0] ? meta.title : "Thread");

    const mcode_project *proj = mcode_store_find_project(store, meta.project_id);
    mcode_thread *dst = mcode_store_add_thread(store, proj, title, meta.agent, meta.model,
                                               meta.auto_approve, meta.workdir, meta.branch);
    if (!dst) return NULL;
    snprintf(dst->project_id, sizeof dst->project_id, "%s", meta.project_id);
    snprintf(dst->reasoning_effort, sizeof dst->reasoning_effort, "%s", meta.reasoning_effort);
    dst->speed_mode = meta.speed_mode;
    dst->perm_mode = meta.perm_mode;
    dst->is_worktree = meta.is_worktree;
    snprintf(dst->worktree_base, sizeof dst->worktree_base, "%s", meta.worktree_base);
    dst->session_id[0] = '\0'; /* Fork starts a clean provider session with copied transcript */

    const mcode_thread *re_src = mcode_store_find_thread(store, meta.id);
    if (re_src) {
        for (int ti = 0; ti < copy_turns && ti < re_src->turn_count; ++ti) {
            const mcode_turn *st = &re_src->turns[ti];
            mcode_turn *dt = mcode_thread_add_turn(dst, mcode_str_cstr(&st->prompt));
            if (!dt) break;
            mcode_image_list_copy(&dt->prompt_images, &st->prompt_images);
            dt->created_at = st->created_at;
            dt->duration_sec = st->duration_sec;
            dt->failed = st->failed;
            dt->steered = st->steered;
            dt->input_tokens = st->input_tokens;
            dt->output_tokens = st->output_tokens;
            dt->cached_tokens = st->cached_tokens;
            dt->context_tokens = st->context_tokens;
            dt->context_window = st->context_window;
            dt->cost_usd = st->cost_usd;
            snprintf(dt->checkpoint_tree, sizeof dt->checkpoint_tree, "%s", st->checkpoint_tree);
            snprintf(dt->plan_title, sizeof dt->plan_title, "%s", st->plan_title);
            if (st->plan_step_count > 0 && st->plan_steps) {
                dt->plan_steps = calloc((size_t)st->plan_step_count, sizeof *dt->plan_steps);
                if (dt->plan_steps) {
                    memcpy(dt->plan_steps, st->plan_steps,
                           (size_t)st->plan_step_count * sizeof *dt->plan_steps);
                    dt->plan_step_count = st->plan_step_count;
                }
            }
            for (int bi = 0; bi < st->block_count; ++bi) {
                const mcode_block *sb = &st->blocks[bi];
                mcode_block *db = mcode_turn_add_block(dt, sb->kind);
                if (!db) break;
                mcode_str_set(&db->text, mcode_str_cstr(&sb->text));
                snprintf(db->tool_id, sizeof db->tool_id, "%s", sb->tool_id);
                snprintf(db->tool_name, sizeof db->tool_name, "%s", sb->tool_name);
                snprintf(db->tool_detail, sizeof db->tool_detail, "%s", sb->tool_detail);
                mcode_str_set(&db->input, mcode_str_cstr(&sb->input));
                mcode_str_set(&db->output, mcode_str_cstr(&sb->output));
                db->status = sb->status;
                snprintf(db->image_path, sizeof db->image_path, "%s", sb->image_path);
                mcode_image_list_copy(&db->images, &sb->images);
                db->notice_tone = sb->notice_tone;
                db->duration_sec = sb->duration_sec;
            }
        }
    }
    dst->turns_dirty = true;
    return dst;
}

bool mcode_store_truncate_turns(mcode_thread *thread, int keep_turns) {
    if (!thread || keep_turns < 0 || keep_turns > thread->turn_count) return false;
    for (int i = keep_turns; i < thread->turn_count; ++i) mcode_turn_free(&thread->turns[i]);
    thread->turn_count = keep_turns;
    thread->session_id[0] = '\0'; /* Reset CLI session since transcript diverged */
    thread->turns_dirty = true;
    thread->updated_at = mcode_now_epoch();
    return true;
}

static void append_md_images(mcode_str *md, const mcode_image_list *imgs) {
    if (!md || !imgs) return;
    for (int ii = 0; ii < imgs->count; ++ii) {
        const char *ip = imgs->items[ii];
        if (!ip || !ip[0]) continue;
        const char *slash = strrchr(ip, '/');
        const char *bslash = strrchr(ip, '\\');
        const char *sep = (bslash && (!slash || bslash > slash)) ? bslash : slash;
        const char *base = (sep && sep[1]) ? sep + 1 : ip;
        char iline[MCODE_PATH_MAX + 256];
        snprintf(iline, sizeof iline, "![%s](%s)\n\n", base, ip);
        mcode_str_append_cstr(md, iline);
    }
}

char *mcode_store_export_thread_markdown(const mcode_thread *thread, const mcode_project *proj) {
    if (!thread) return NULL;
    mcode_str md;
    mcode_str_init(&md);
    char hdr[512];
    snprintf(hdr, sizeof hdr, "# %s\n\n- **Agent:** %s%s%s%s\n- **Project:** %s\n- **Branch:** %s\n\n---\n\n",
             thread->title[0] ? thread->title : "Untitled Thread",
             mcode_agent_label(thread->agent),
             thread->model[0] ? " (`" : "", thread->model, thread->model[0] ? "`)" : "",
             proj ? proj->name : (thread->workdir[0] ? thread->workdir : "None"),
             thread->branch[0] ? thread->branch : "HEAD");
    mcode_str_append_cstr(&md, hdr);

    for (int ti = 0; ti < thread->turn_count; ++ti) {
        const mcode_turn *tr = &thread->turns[ti];
        mcode_str_append_cstr(&md, "## User\n\n");
        append_md_images(&md, &tr->prompt_images);
        mcode_str_append_cstr(&md, mcode_str_cstr(&tr->prompt));
        mcode_str_append_cstr(&md, "\n\n## Assistant\n\n");

        for (int bi = 0; bi < tr->block_count; ++bi) {
            const mcode_block *b = &tr->blocks[bi];
            if (b->kind == MCODE_BLOCK_TEXT || b->kind == MCODE_BLOCK_PLAN) {
                const char *txt = mcode_str_cstr(&b->text);
                if (txt[0]) {
                    if (b->kind == MCODE_BLOCK_PLAN) mcode_str_append_cstr(&md, "### Proposed Plan\n\n");
                    mcode_str_append_cstr(&md, txt);
                    mcode_str_append_cstr(&md, "\n\n");
                }
            } else if (b->kind == MCODE_BLOCK_TOOL) {
                char tline[512];
                snprintf(tline, sizeof tline, "- Tool `%s`%s%s\n",
                         b->tool_name[0] ? b->tool_name : "tool",
                         b->tool_detail[0] ? ": " : "", b->tool_detail);
                mcode_str_append_cstr(&md, tline);
            } else if (b->kind == MCODE_BLOCK_ERROR || b->kind == MCODE_BLOCK_STEER) {
                if (b->kind == MCODE_BLOCK_STEER) append_md_images(&md, &b->images);
                mcode_str_append_cstr(&md, b->kind == MCODE_BLOCK_ERROR ? "> **Error:** " : "> **Steered:** ");
                mcode_str_append_cstr(&md, mcode_str_cstr(&b->text));
                mcode_str_append_cstr(&md, "\n\n");
            }
        }
        if (tr->plan_step_count > 0 && tr->plan_steps) {
            mcode_str_append_cstr(&md, "### Plan Steps\n\n");
            for (int pi = 0; pi < tr->plan_step_count; ++pi) {
                char sline[320];
                snprintf(sline, sizeof sline, "- %s %s\n",
                         tr->plan_steps[pi].status == CUI_TASK_DONE ? "[x]" : "[ ]",
                         tr->plan_steps[pi].title);
                mcode_str_append_cstr(&md, sline);
            }
            mcode_str_append_cstr(&md, "\n");
        }
        mcode_str_append_cstr(&md, "---\n\n");
    }

    char *out = md.data ? md.data : strdup("");
    md.data = NULL;
    mcode_str_free(&md);
    return out;
}
