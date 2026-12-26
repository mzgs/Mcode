#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_store.h"
#include "mcode_agent.h"
#include "mcode_git.h"
#include "app_log.h"
#include <sqlite3.h>
#include <yyjson.h>

#include <ctype.h>
#include <errno.h>
#include <limits.h>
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
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#endif

static bool contains_icase(const char *haystack, const char *needle) {
    if (!needle || !needle[0]) return true;
    if (!haystack || !haystack[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

static bool id_list_contains(char (*arr)[MCODE_ID_MAX], int count, const char *id) {
    if (!arr || count <= 0 || !id || !id[0]) return false;
    for (int i = 0; i < count; ++i) {
        if (strcmp(arr[i], id) == 0) return true;
    }
    return false;
}

static bool id_list_add(char (**arr)[MCODE_ID_MAX], int *count, int *cap, const char *id) {
    if (!arr || !count || !cap || !id || !id[0]) return false;
    if (id_list_contains(*arr, *count, id)) return false;
    if (*count >= *cap) {
        int nc = *cap ? *cap * 2 : 16;
        char (*grown)[MCODE_ID_MAX] = realloc(*arr, (size_t)nc * sizeof *grown);
        if (!grown) return false;
        *arr = grown;
        *cap = nc;
    }
    snprintf((*arr)[(*count)++], MCODE_ID_MAX, "%s", id);
    return true;
}

static bool id_list_remove(char (*arr)[MCODE_ID_MAX], int *count, const char *id) {
    if (!arr || !count || *count <= 0 || !id || !id[0]) return false;
    for (int i = 0; i < *count; ++i) {
        if (strcmp(arr[i], id) == 0) {
            if (i + 1 < *count) {
                memmove(&arr[i], &arr[i + 1], (size_t)(*count - i - 1) * sizeof arr[0]);
            }
            (*count)--;
            return true;
        }
    }
    return false;
}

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
    store->settled_cursor_pos = INT64_MAX;
    store->settled_cursor_exhausted = true;
    store->revision = 1;
}

void mcode_store_free(mcode_store *store) {
    if (!store) return;
    if (store->db) {
        sqlite3_close(store->db);
        store->db = NULL;
    }
    for (int i = 0; i < store->thread_count; ++i) {
        mcode_thread_free(&store->threads[i]);
    }
    free(store->threads);
    free(store->projects);
    free(store->snippets);
    free(store->deleted_thread_ids);
    free(store->deleted_project_ids);
    free(store->collapsed_remote_workers);
    free(store->collapsed_remote_projects);
    memset(store, 0, sizeof *store);
}

bool mcode_store_is_remote_worker_collapsed(const mcode_store *store, const char *worker_id) {
    if (!store || !worker_id || !worker_id[0]) return false;
    return id_list_contains(store->collapsed_remote_workers,
                            store->collapsed_remote_worker_count, worker_id);
}

bool mcode_store_set_remote_worker_collapsed(mcode_store *store, const char *worker_id,
                                             bool collapsed) {
    if (!store || !worker_id || !worker_id[0]) return false;
    if (collapsed) {
        return id_list_add(&store->collapsed_remote_workers,
                           &store->collapsed_remote_worker_count,
                           &store->collapsed_remote_worker_cap, worker_id);
    }
    return id_list_remove(store->collapsed_remote_workers,
                          &store->collapsed_remote_worker_count, worker_id);
}

bool mcode_store_is_remote_project_collapsed(const mcode_store *store,
                                             const char *local_project_id) {
    if (!store || !local_project_id || !local_project_id[0]) return false;
    return id_list_contains(store->collapsed_remote_projects,
                            store->collapsed_remote_project_count, local_project_id);
}

bool mcode_store_set_remote_project_collapsed(mcode_store *store, const char *local_project_id,
                                              bool collapsed) {
    if (!store || !local_project_id || !local_project_id[0]) return false;
    if (collapsed) {
        return id_list_add(&store->collapsed_remote_projects,
                           &store->collapsed_remote_project_count,
                           &store->collapsed_remote_project_cap, local_project_id);
    }
    return id_list_remove(store->collapsed_remote_projects,
                          &store->collapsed_remote_project_count, local_project_id);
}

mcode_project *mcode_store_find_project(mcode_store *store, const char *id) {
    if (!store || !id || !id[0]) return NULL;
    for (int i = 0; i < store->project_count; ++i) {
        if (strcmp(store->projects[i].id, id) == 0) return &store->projects[i];
    }
    return NULL;
}

static const mcode_project *find_project_const(const mcode_store *store, const char *id) {
    if (!store || !id || !id[0]) return NULL;
    for (int i = 0; i < store->project_count; ++i) {
        if (strcmp(store->projects[i].id, id) == 0) return &store->projects[i];
    }
    return NULL;
}

static bool store_paths_equal(const char *a, const char *b) {
#ifdef _WIN32
    while (*a && *b) {
        char ca = (*a == '/') ? '\\' : *a;
        char cb = (*b == '/') ? '\\' : *b;
        if (ca != cb) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
#else
    return strcmp(a, b) == 0;
#endif
}

mcode_project *mcode_store_find_project_by_path(mcode_store *store, const char *path) {
    if (!store || !path || !path[0]) return NULL;
    char norm[MCODE_PATH_MAX];
    mcode_normalize_path(norm, sizeof norm, path);
    if (!norm[0]) return NULL;
    for (int i = 0; i < store->project_count; ++i) {
        if (store_paths_equal(store->projects[i].path, norm)) return &store->projects[i];
    }
    return NULL;
}

static void derive_folder_name(const char *path, char *out, size_t cap) {
    if (!path || !path[0]) {
        snprintf(out, cap, "Project");
        return;
    }
    size_t len = strlen(path);
    while (len > 1 && (path[len - 1] == '/' || path[len - 1] == '\\')) --len;
    const char *slash = NULL;
    for (size_t i = len; i > 0; --i) {
        if (path[i - 1] == '/' || path[i - 1] == '\\') { slash = path + i; break; }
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
    /* Keep remote projects within their worker's slice so projects[0] stays local when any local project exists. */
    int target = 0;
    if (mcode_project_is_remote(&store->projects[idx])) {
        const char *wid = store->projects[idx].remote_worker_id;
        target = idx;
        for (int i = 0; i < idx; ++i) {
            if (mcode_project_is_remote(&store->projects[i]) &&
                strcmp(store->projects[i].remote_worker_id, wid) == 0) {
                target = i;
                break;
            }
        }
    }
    if (idx > target) {
        mcode_project tmp = store->projects[idx];
        memmove(&store->projects[target + 1], &store->projects[target],
                (size_t)(idx - target) * sizeof store->projects[0]);
        store->projects[target] = tmp;
        store->revision++;
    }
    return &store->projects[target];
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
    p->open_cursor_pos = INT64_MAX;
    p->open_cursor_exhausted = true;
    mcode_git_inspect_repo(p->path, &p->is_git_repo,
                           p->default_branch, sizeof p->default_branch,
                           p->remote_url, sizeof p->remote_url);
    add_default_quick_actions(p);
    store->revision++;
    return p;
}

bool mcode_store_remove_project(mcode_store *store, const char *id) {
    if (!store || !id || !id[0]) return false;
    int idx = -1;
    for (int i = 0; i < store->project_count; ++i) {
        if (strcmp(store->projects[i].id, id) == 0) { idx = i; break; }
    }
    if (idx < 0) return false;
    bool was_selected = (strcmp(store->selected_project_id, id) == 0);
    if (!mcode_project_is_remote(&store->projects[idx])) {
        id_list_add(&store->deleted_project_ids, &store->deleted_project_count,
                    &store->deleted_project_cap, id);
    }
    if (idx + 1 < store->project_count) {
        memmove(&store->projects[idx], &store->projects[idx + 1],
                (size_t)(store->project_count - idx - 1) * sizeof store->projects[0]);
    }
    store->project_count--;
    if (was_selected) store->selected_project_id[0] = '\0';
    for (int i = store->snippet_count - 1; i >= 0; --i) {
        if (strcmp(store->snippets[i].project_id, id) == 0) {
            if (i + 1 < store->snippet_count) {
                memmove(&store->snippets[i], &store->snippets[i + 1],
                        (size_t)(store->snippet_count - i - 1) * sizeof store->snippets[0]);
            }
            store->snippet_count--;
        }
    }
    store->revision++;
    return true;
}

static mcode_prompt_snippet *store_append_snippet(mcode_store *store, const char *id,
                                                  const char *project_id,
                                                  const char *name, const char *body) {
    if (!store || !name || !name[0] || !body || !body[0]) return NULL;
    if (store->snippet_count >= store->snippet_cap) {
        int new_cap = store->snippet_cap ? store->snippet_cap * 2 : 16;
        mcode_prompt_snippet *grown = realloc(store->snippets, (size_t)new_cap * sizeof *grown);
        if (!grown) return NULL;
        store->snippets = grown;
        store->snippet_cap = new_cap;
    }
    mcode_prompt_snippet *sn = &store->snippets[store->snippet_count++];
    memset(sn, 0, sizeof *sn);
    if (id && id[0]) mcode_utf8_copy(sn->id, sizeof sn->id, id);
    else mcode_gen_id(sn->id, sizeof sn->id, "snip");
    if (project_id && project_id[0]) mcode_utf8_copy(sn->project_id, sizeof sn->project_id, project_id);
    mcode_utf8_copy(sn->name, sizeof sn->name, name);
    mcode_utf8_copy(sn->body, sizeof sn->body, body);
    return sn;
}

mcode_prompt_snippet *mcode_store_add_snippet(mcode_store *store, const char *project_id,
                                              const char *name, const char *body) {
    mcode_prompt_snippet *sn = store_append_snippet(store, NULL, project_id, name, body);
    if (sn) store->revision++;
    return sn;
}

mcode_prompt_snippet *mcode_store_find_snippet(mcode_store *store, const char *id) {
    if (!store || !id || !id[0]) return NULL;
    for (int i = 0; i < store->snippet_count; ++i) {
        if (strcmp(store->snippets[i].id, id) == 0) return &store->snippets[i];
    }
    return NULL;
}

bool mcode_store_update_snippet(mcode_store *store, const char *id, const char *project_id,
                                const char *name, const char *body) {
    mcode_prompt_snippet *sn = mcode_store_find_snippet(store, id);
    if (!sn || !name || !name[0] || !body || !body[0]) return false;
    sn->project_id[0] = '\0';
    if (project_id && project_id[0]) mcode_utf8_copy(sn->project_id, sizeof sn->project_id, project_id);
    mcode_utf8_copy(sn->name, sizeof sn->name, name);
    mcode_utf8_copy(sn->body, sizeof sn->body, body);
    store->revision++;
    return true;
}

bool mcode_store_remove_snippet(mcode_store *store, const char *id) {
    if (!store || !id || !id[0]) return false;
    for (int i = 0; i < store->snippet_count; ++i) {
        if (strcmp(store->snippets[i].id, id) == 0) {
            if (i + 1 < store->snippet_count) {
                memmove(&store->snippets[i], &store->snippets[i + 1],
                        (size_t)(store->snippet_count - i - 1) * sizeof store->snippets[0]);
            }
            store->snippet_count--;
            store->revision++;
            return true;
        }
    }
    return false;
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
    t->db_state = MCODE_THREAD_ACTIVE;
    t->created_at = mcode_now_epoch();
    t->updated_at = t->created_at;
    t->position = store->next_thread_pos++;
    t->in_db = false;
    t->turns_loaded = true;
    t->last_turn_access_seq = ++store->turn_access_seq;
    t->selected_diff_file = -1;
    snprintf(store->selected_thread_id, sizeof store->selected_thread_id, "%s", t->id);
    store->revision++;
    return t;
}

bool mcode_store_remove_thread(mcode_store *store, const char *id) {
    if (!store || !id || !id[0]) return false;
    int idx = -1;
    for (int i = 0; i < store->thread_count; ++i) {
        if (strcmp(store->threads[i].id, id) == 0) { idx = i; break; }
    }
    if (idx < 0) return false;
    bool was_selected = (strcmp(store->selected_thread_id, id) == 0);
    mcode_thread *victim = &store->threads[idx];
    if (victim->in_db) {
        id_list_add(&store->deleted_thread_ids, &store->deleted_thread_count,
                    &store->deleted_thread_cap, id);
    }
    if (victim->in_db && !mcode_thread_is_comparison_child(victim)) {
        if (victim->db_state == MCODE_THREAD_SETTLED) {
            if (store->total_settled_threads > 0) store->total_settled_threads--;
        } else {
            mcode_project *p = mcode_store_find_project(store, victim->project_id);
            if (p && p->total_open_threads > 0) p->total_open_threads--;
        }
    }
    mcode_thread_free(victim);
    if (idx + 1 < store->thread_count) {
        memmove(&store->threads[idx], &store->threads[idx + 1],
                (size_t)(store->thread_count - idx - 1) * sizeof store->threads[0]);
    }
    store->thread_count--;
    if (was_selected) {
        if (store->thread_count > 0) {
            int next = idx < store->thread_count ? idx : store->thread_count - 1;
            snprintf(store->selected_thread_id, sizeof store->selected_thread_id, "%s",
                     store->threads[next].id);
        } else {
            store->selected_thread_id[0] = '\0';
        }
    }
    store->revision++;
    return true;
}

static const char *jstr_or(yyjson_val *obj, const char *key, const char *fallback) {
    yyjson_val *v = yyjson_is_obj(obj) ? yyjson_obj_get(obj, key) : NULL;
    return yyjson_is_str(v) ? yyjson_get_str(v) : fallback;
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

static const char *speed_mode_to_str(mcode_speed_mode mode) {
    if (mode == MCODE_SPEED_FAST) return "fast";
    if (mode == MCODE_SPEED_STANDARD) return "standard";
    return "";
}

static mcode_speed_mode parse_speed_mode(const char *spd) {
    if (!spd) return MCODE_SPEED_DEFAULT;
    if (strcmp(spd, "fast") == 0) return MCODE_SPEED_FAST;
    if (strcmp(spd, "standard") == 0) return MCODE_SPEED_STANDARD;
    return MCODE_SPEED_DEFAULT;
}

static const char *permission_mode_to_str(mcode_permission_mode mode) {
    if (mode == MCODE_PERM_SUPERVISED) return "supervised";
    if (mode == MCODE_PERM_FULL_ACCESS) return "full_access";
    if (mode == MCODE_PERM_PLAN) return "plan";
    return "accept_edits";
}

static void apply_permission_mode(mcode_thread *t, const char *pm, bool auto_approve) {
    t->auto_approve = auto_approve;
    if (pm && strcmp(pm, "supervised") == 0) {
        t->perm_mode = MCODE_PERM_SUPERVISED;
        t->auto_approve = false;
    } else if (pm && strcmp(pm, "accept_edits") == 0) {
        t->perm_mode = MCODE_PERM_ACCEPT_EDITS;
        t->auto_approve = false;
    } else if (pm && strcmp(pm, "full_access") == 0) {
        t->perm_mode = MCODE_PERM_FULL_ACCESS;
        t->auto_approve = true;
    } else if (pm && strcmp(pm, "plan") == 0) {
        t->perm_mode = MCODE_PERM_PLAN;
        t->auto_approve = false;
    } else {
        t->perm_mode = t->auto_approve ? MCODE_PERM_FULL_ACCESS : MCODE_PERM_ACCEPT_EDITS;
    }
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

static void json_arr_add_utf8(yyjson_mut_doc *doc, yyjson_mut_val *arr, const char *s) {
    if (!s || !s[0]) {
        yyjson_mut_arr_add_str(doc, arr, "");
        return;
    }
    size_t len = strlen(s);
    if (mcode_utf8_is_valid(s, len)) {
        yyjson_mut_arr_add_strn(doc, arr, s, len);
        return;
    }
    mcode_str clean;
    mcode_str_init(&clean);
    if (mcode_utf8_sanitize(&clean, s, len)) {
        yyjson_mut_arr_add_strncpy(doc, arr, mcode_str_cstr(&clean), clean.len);
    } else {
        yyjson_mut_arr_add_str(doc, arr, "");
    }
    mcode_str_free(&clean);
}

static void json_obj_add_utf8(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                              const char *key, const char *s) {
    if (!s || !s[0]) {
        yyjson_mut_obj_add_str(doc, obj, key, "");
        return;
    }
    size_t len = strlen(s);
    if (mcode_utf8_is_valid(s, len)) {
        yyjson_mut_obj_add_strn(doc, obj, key, s, len);
        return;
    }
    mcode_str clean;
    mcode_str_init(&clean);
    if (mcode_utf8_sanitize(&clean, s, len)) {
        yyjson_mut_obj_add_strncpy(doc, obj, key, mcode_str_cstr(&clean), clean.len);
    } else {
        yyjson_mut_obj_add_str(doc, obj, key, "");
    }
    mcode_str_free(&clean);
}

static void json_obj_add_finite_real(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                                     const char *key, double val) {
    yyjson_mut_obj_add_real(doc, obj, key, isfinite(val) ? val : 0.0);
}

static char *write_mut_doc_json(yyjson_mut_doc *doc, const char *what) {
    yyjson_write_err werr;
    memset(&werr, 0, sizeof werr);
    char *out = yyjson_mut_write_opts(doc, 0, NULL, NULL, &werr);
    if (!out) {
        app_log_error("JSON serialize (%s) failed: %s",
                      what ? what : "unknown", werr.msg ? werr.msg : "unknown");
    }
    return out;
}

static yyjson_mut_val *serialize_image_list_json(yyjson_mut_doc *doc, const mcode_image_list *list) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    for (int i = 0; i < list->count; ++i) {
        if (list->items[i] && list->items[i][0]) {
            json_arr_add_utf8(doc, arr, list->items[i]);
        }
    }
    return arr;
}

static void load_actions_from_arr(mcode_project *p, yyjson_val *acts) {
    if (!p || !yyjson_is_arr(acts)) return;
    size_t j, jmax;
    yyjson_val *av;
    yyjson_arr_foreach(acts, j, jmax, av) {
        if (p->action_count >= MCODE_MAX_QUICK_ACTIONS || !yyjson_is_obj(av)) break;
        mcode_quick_action *a = &p->actions[p->action_count++];
        snprintf(a->name, sizeof a->name, "%s", jstr_or(av, "name", "Action"));
        snprintf(a->command, sizeof a->command, "%s", jstr_or(av, "command", ""));
    }
}

static void load_queued_msgs_from_arr(mcode_thread *t, yyjson_val *qmsgs) {
    if (!t || !yyjson_is_arr(qmsgs)) return;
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

static void load_blocks_from_arr(mcode_turn *turn, yyjson_val *blocks) {
    if (!turn || !yyjson_is_arr(blocks)) return;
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

static void load_plan_steps_from_arr(mcode_turn *turn, yyjson_val *psteps) {
    if (!turn || !yyjson_is_arr(psteps)) return;
    size_t pn = yyjson_arr_size(psteps);
    if (pn > MCODE_MAX_PLAN_STEPS) pn = MCODE_MAX_PLAN_STEPS;
    if (pn == 0) return;
    turn->plan_steps = calloc(pn, sizeof *turn->plan_steps);
    if (!turn->plan_steps) return;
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

static yyjson_val *parse_json_str_arr(const char *json, yyjson_doc **out_doc) {
    *out_doc = NULL;
    if (!json || !json[0] || strcmp(json, "[]") == 0) return NULL;
    size_t len = strlen(json);
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) {
        doc = yyjson_read(json, len, YYJSON_READ_ALLOW_INVALID_UNICODE);
        if (doc) app_log_warn("Recovered SQLite JSON containing invalid UTF-8 bytes");
    }
    if (!doc) return NULL;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_arr(root)) {
        yyjson_doc_free(doc);
        return NULL;
    }
    *out_doc = doc;
    return root;
}

static char *serialize_android_signing_json_str(const mcode_project *p) {
    if (!p || (!p->android_sign_store_path[0] && !p->android_sign_key_alias[0])) {
        return strdup("");
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return NULL;
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, obj);
    json_obj_add_utf8(doc, obj, "store_path", p->android_sign_store_path);
    json_obj_add_utf8(doc, obj, "store_pass", p->android_sign_store_pass);
    json_obj_add_utf8(doc, obj, "key_alias", p->android_sign_key_alias);
    json_obj_add_utf8(doc, obj, "key_pass", p->android_sign_key_pass);
    char *out = write_mut_doc_json(doc, "android_signing");
    yyjson_mut_doc_free(doc);
    return out;
}

static void load_android_signing_json(mcode_project *p, const char *json) {
    if (!p || !json || !json[0]) return;
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (yyjson_is_obj(root)) {
        yyjson_val *v = yyjson_obj_get(root, "store_path");
        if (yyjson_is_str(v)) {
            snprintf(p->android_sign_store_path, sizeof p->android_sign_store_path, "%s", yyjson_get_str(v));
        }
        v = yyjson_obj_get(root, "store_pass");
        if (yyjson_is_str(v)) {
            snprintf(p->android_sign_store_pass, sizeof p->android_sign_store_pass, "%s", yyjson_get_str(v));
        }
        v = yyjson_obj_get(root, "key_alias");
        if (yyjson_is_str(v)) {
            snprintf(p->android_sign_key_alias, sizeof p->android_sign_key_alias, "%s", yyjson_get_str(v));
        }
        v = yyjson_obj_get(root, "key_pass");
        if (yyjson_is_str(v)) {
            snprintf(p->android_sign_key_pass, sizeof p->android_sign_key_pass, "%s", yyjson_get_str(v));
        }
    }
    yyjson_doc_free(doc);
}

static char *serialize_actions_json_str(const mcode_project *p) {
    if (!p || p->action_count <= 0) return strdup("[]");
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return NULL;
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    yyjson_mut_doc_set_root(doc, arr);
    for (int j = 0; j < p->action_count; ++j) {
        yyjson_mut_val *ao = yyjson_mut_obj(doc);
        json_obj_add_utf8(doc, ao, "name", p->actions[j].name);
        json_obj_add_utf8(doc, ao, "command", p->actions[j].command);
        yyjson_mut_arr_append(arr, ao);
    }
    char *out = write_mut_doc_json(doc, "project_actions");
    yyjson_mut_doc_free(doc);
    return out;
}

static char *serialize_queued_msgs_json_str(const mcode_thread *t) {
    if (!t || t->queued_count <= 0) return strdup("[]");
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return NULL;
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    yyjson_mut_doc_set_root(doc, arr);
    for (int qi = 0; qi < t->queued_count; ++qi) {
        const mcode_queued_msg *qm = &t->queued_msgs[qi];
        yyjson_mut_val *qo = yyjson_mut_obj(doc);
        json_obj_add_utf8(doc, qo, "id", qm->id);
        json_obj_add_utf8(doc, qo, "text", mcode_str_cstr(&qm->text));
        if (qm->images.count > 0) {
            yyjson_mut_obj_add_val(doc, qo, "images", serialize_image_list_json(doc, &qm->images));
        }
        yyjson_mut_obj_add_sint(doc, qo, "created_at", qm->created_at);
        yyjson_mut_arr_append(arr, qo);
    }
    char *out = write_mut_doc_json(doc, "queued_msgs");
    yyjson_mut_doc_free(doc);
    return out;
}

static char *serialize_image_list_json_str(const mcode_image_list *list) {
    if (!list || list->count <= 0) return strdup("[]");
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return NULL;
    yyjson_mut_val *arr = serialize_image_list_json(doc, list);
    yyjson_mut_doc_set_root(doc, arr);
    char *out = write_mut_doc_json(doc, "prompt_images");
    yyjson_mut_doc_free(doc);
    return out;
}

static char *serialize_blocks_json_str(const mcode_turn *tr) {
    if (!tr || tr->block_count <= 0) return strdup("[]");
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return NULL;
    yyjson_mut_val *blocks = yyjson_mut_arr(doc);
    yyjson_mut_doc_set_root(doc, blocks);
    for (int bi = 0; bi < tr->block_count; ++bi) {
        const mcode_block *b = &tr->blocks[bi];
        yyjson_mut_val *bo = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_int(doc, bo, "kind", (int)b->kind);
        json_obj_add_utf8(doc, bo, "text", mcode_str_cstr(&b->text));
        if (b->kind == MCODE_BLOCK_TOOL) {
            json_obj_add_utf8(doc, bo, "tool_id", b->tool_id);
            json_obj_add_utf8(doc, bo, "tool_name", b->tool_name);
            json_obj_add_utf8(doc, bo, "tool_detail", b->tool_detail);
            json_obj_add_utf8(doc, bo, "input", mcode_str_cstr(&b->input));
            json_obj_add_utf8(doc, bo, "output", mcode_str_cstr(&b->output));
            yyjson_mut_obj_add_int(doc, bo, "status", (int)b->status);
        } else if (b->kind == MCODE_BLOCK_IMAGE && b->image_path[0]) {
            json_obj_add_utf8(doc, bo, "image_path", b->image_path);
        } else if (b->kind == MCODE_BLOCK_STEER && b->images.count > 0) {
            yyjson_mut_obj_add_val(doc, bo, "images", serialize_image_list_json(doc, &b->images));
        } else if (b->kind == MCODE_BLOCK_NOTICE) {
            yyjson_mut_obj_add_str(doc, bo, "notice_tone", tone_to_str(b->notice_tone));
        }
        json_obj_add_finite_real(doc, bo, "duration_sec", b->duration_sec);
        yyjson_mut_arr_append(blocks, bo);
    }
    char *out = write_mut_doc_json(doc, "turn_blocks");
    yyjson_mut_doc_free(doc);
    return out;
}

static char *serialize_plan_steps_json_str(const mcode_turn *tr) {
    if (!tr || tr->plan_step_count <= 0 || !tr->plan_steps) return strdup("[]");
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return NULL;
    yyjson_mut_val *parr = yyjson_mut_arr(doc);
    yyjson_mut_doc_set_root(doc, parr);
    for (int pi = 0; pi < tr->plan_step_count; ++pi) {
        yyjson_mut_val *po = yyjson_mut_obj(doc);
        json_obj_add_utf8(doc, po, "title", tr->plan_steps[pi].title);
        if (tr->plan_steps[pi].detail[0]) {
            json_obj_add_utf8(doc, po, "detail", tr->plan_steps[pi].detail);
        }
        yyjson_mut_obj_add_int(doc, po, "status", (int)tr->plan_steps[pi].status);
        yyjson_mut_arr_append(parr, po);
    }
    char *out = write_mut_doc_json(doc, "plan_steps");
    yyjson_mut_doc_free(doc);
    return out;
}

/* ── SQLite persistence (WAL mode, FTS5, pagination) ─────────────────────── */

static const char *col_text_or(sqlite3_stmt *st, int col, const char *fallback) {
    const unsigned char *s = sqlite3_column_text(st, col);
    return s ? (const char *)s : fallback;
}

static bool exec_sql(sqlite3 *db, const char *sql) {
    char *err = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK) {
        app_log_error("SQLite error (%d): %s", rc, err ? err : sqlite3_errmsg(db));
        sqlite3_free(err);
        return false;
    }
    return true;
}

static bool table_exists(sqlite3 *db, const char *table) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?1;",
            -1, &st, NULL) != SQLITE_OK) {
        return false;
    }
    sqlite3_bind_text(st, 1, table, -1, SQLITE_STATIC);
    bool exists = (sqlite3_step(st) == SQLITE_ROW);
    sqlite3_finalize(st);
    return exists;
}

static bool table_has_column(sqlite3 *db, const char *table, const char *column) {
    char sql[128];
    snprintf(sql, sizeof sql, "PRAGMA table_info(%s);", table);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        return false;
    }
    bool found = false;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(st, 1);
        if (name && strcmp(name, column) == 0) {
            found = true;
            break;
        }
    }
    sqlite3_finalize(st);
    return found;
}

static void path_stat_info(const char *path, bool *out_exists, bool *out_is_dir, int64_t *out_size) {
    if (out_exists) *out_exists = false;
    if (out_is_dir) *out_is_dir = false;
    if (out_size) *out_size = 0;
    if (!path || !path[0]) return;
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (out_exists) *out_exists = true;
    if (out_is_dir) *out_is_dir = S_ISDIR(st.st_mode);
    if (out_size) *out_size = (int64_t)st.st_size;
}

static bool is_sqlite_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char hdr[16];
    size_t n = fread(hdr, 1, sizeof hdr, f);
    fclose(f);
    return n == sizeof hdr && memcmp(hdr, "SQLite format 3\0", 16) == 0;
}

static const char *MCODE_STORE_SCHEMA_SQL =
    "CREATE TABLE IF NOT EXISTS app_state ("
    "  id INTEGER PRIMARY KEY CHECK (id = 1),"
    "  selected_project_id TEXT NOT NULL DEFAULT '',"
    "  selected_thread_id TEXT NOT NULL DEFAULT '',"
    "  default_project_dir TEXT NOT NULL DEFAULT '',"
    "  sidebar_ratio REAL NOT NULL DEFAULT 0.21,"
    "  diff_ratio REAL NOT NULL DEFAULT 0.74,"
    "  right_split_ratio REAL NOT NULL DEFAULT 0.30,"
    "  terminal_ratio REAL NOT NULL DEFAULT 0.72,"
    "  show_sidebar INTEGER NOT NULL DEFAULT 1,"
    "  show_diff_panel INTEGER NOT NULL DEFAULT 1,"
    "  show_terminal_panel INTEGER NOT NULL DEFAULT 0,"
    "  diff_inline_mode INTEGER NOT NULL DEFAULT 0,"
    "  settled_expanded INTEGER NOT NULL DEFAULT 0,"
    "  changes_expanded INTEGER NOT NULL DEFAULT 1,"
    "  files_expanded INTEGER NOT NULL DEFAULT 1"
    ");"
    "CREATE TABLE IF NOT EXISTS projects ("
    "  id TEXT PRIMARY KEY,"
    "  position INTEGER NOT NULL DEFAULT 0,"
    "  name TEXT NOT NULL DEFAULT '',"
    "  path TEXT NOT NULL DEFAULT '',"
    "  default_branch TEXT NOT NULL DEFAULT '',"
    "  remote_url TEXT NOT NULL DEFAULT '',"
    "  is_git_repo INTEGER NOT NULL DEFAULT 0,"
    "  collapsed INTEGER NOT NULL DEFAULT 0,"
    "  custom_instructions TEXT NOT NULL DEFAULT '',"
    "  env_vars TEXT NOT NULL DEFAULT '',"
    "  mcp_config_path TEXT NOT NULL DEFAULT '',"
    "  actions_json TEXT NOT NULL DEFAULT '[]',"
    "  android_signing_json TEXT NOT NULL DEFAULT ''"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_projects_position ON projects(position);"
    "CREATE TABLE IF NOT EXISTS threads ("
    "  id TEXT PRIMARY KEY,"
    "  position INTEGER NOT NULL DEFAULT 0,"
    "  project_id TEXT NOT NULL DEFAULT '',"
    "  title TEXT NOT NULL DEFAULT '',"
    "  agent INTEGER NOT NULL DEFAULT 0,"
    "  model TEXT NOT NULL DEFAULT '',"
    "  reasoning_effort TEXT NOT NULL DEFAULT '',"
    "  speed_mode TEXT NOT NULL DEFAULT '',"
    "  permission_mode TEXT NOT NULL DEFAULT 'accept_edits',"
    "  auto_approve INTEGER NOT NULL DEFAULT 0,"
    "  workdir TEXT NOT NULL DEFAULT '',"
    "  branch TEXT NOT NULL DEFAULT '',"
    "  is_worktree INTEGER NOT NULL DEFAULT 0,"
    "  worktree_base TEXT NOT NULL DEFAULT '',"
    "  session_id TEXT NOT NULL DEFAULT '',"
    "  session_fork_pending INTEGER NOT NULL DEFAULT 0,"
    "  fork_last_turn_id TEXT NOT NULL DEFAULT '',"
    "  revert_before_turn_id TEXT NOT NULL DEFAULT '',"
    "  state INTEGER NOT NULL DEFAULT 0,"
    "  created_at INTEGER NOT NULL DEFAULT 0,"
    "  updated_at INTEGER NOT NULL DEFAULT 0,"
    "  scroll_y REAL,"
    "  scroll_at_bottom INTEGER NOT NULL DEFAULT 0,"
    "  queued_messages_json TEXT NOT NULL DEFAULT '[]',"
    "  turn_count INTEGER NOT NULL DEFAULT 0,"
    "  last_turn_failed INTEGER NOT NULL DEFAULT 0,"
    "  comparison_id TEXT NOT NULL DEFAULT ''"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_threads_position ON threads(position);"
    "CREATE INDEX IF NOT EXISTS idx_threads_proj_state_pos ON threads(project_id, state, position DESC);"
    "CREATE INDEX IF NOT EXISTS idx_threads_state_pos ON threads(state, position DESC);"
    "CREATE TABLE IF NOT EXISTS turns ("
    "  thread_id TEXT NOT NULL REFERENCES threads(id) ON DELETE CASCADE,"
    "  turn_index INTEGER NOT NULL,"
    "  prompt TEXT NOT NULL DEFAULT '',"
    "  prompt_images_json TEXT NOT NULL DEFAULT '[]',"
    "  created_at INTEGER NOT NULL DEFAULT 0,"
    "  duration_sec REAL NOT NULL DEFAULT 0,"
    "  failed INTEGER NOT NULL DEFAULT 0,"
    "  steered INTEGER NOT NULL DEFAULT 0,"
    "  input_tokens INTEGER NOT NULL DEFAULT 0,"
    "  output_tokens INTEGER NOT NULL DEFAULT 0,"
    "  cached_tokens INTEGER NOT NULL DEFAULT 0,"
    "  context_tokens INTEGER NOT NULL DEFAULT 0,"
    "  context_window INTEGER NOT NULL DEFAULT 0,"
    "  cost_usd REAL NOT NULL DEFAULT 0,"
    "  checkpoint_tree TEXT NOT NULL DEFAULT '',"
    "  provider_turn_id TEXT NOT NULL DEFAULT '',"
    "  plan_title TEXT NOT NULL DEFAULT '',"
    "  plan_steps_json TEXT NOT NULL DEFAULT '[]',"
    "  blocks_json TEXT NOT NULL DEFAULT '[]',"
    "  PRIMARY KEY (thread_id, turn_index)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_turns_created ON turns(created_at);"
    "CREATE VIRTUAL TABLE IF NOT EXISTS thread_fts USING fts5("
    "  thread_id UNINDEXED,"
    "  title,"
    "  branch,"
    "  project_name,"
    "  body,"
    "  tokenize = 'unicode61'"
    ");"
    "CREATE TRIGGER IF NOT EXISTS trg_threads_ad AFTER DELETE ON threads BEGIN"
    "  DELETE FROM thread_fts WHERE thread_id = old.id;"
    "END;"
    "CREATE TABLE IF NOT EXISTS remote_collapsed ("
    "  kind TEXT NOT NULL,"
    "  id TEXT NOT NULL,"
    "  PRIMARY KEY (kind, id)"
    ");"
    "CREATE TABLE IF NOT EXISTS prompt_snippets ("
    "  id TEXT PRIMARY KEY,"
    "  project_id TEXT NOT NULL DEFAULT '',"
    "  name TEXT NOT NULL,"
    "  body TEXT NOT NULL,"
    "  position INTEGER NOT NULL DEFAULT 0"
    ");";

static void append_text_blocks_from_json(mcode_str *body, const char *blocks_json) {
    yyjson_doc *bdoc = NULL;
    yyjson_val *barr = parse_json_str_arr(blocks_json, &bdoc);
    if (barr) {
        size_t bi, bmax;
        yyjson_val *bv;
        yyjson_arr_foreach(barr, bi, bmax, bv) {
            if (!yyjson_is_obj(bv)) continue;
            if (jint_or(bv, "kind", MCODE_BLOCK_TEXT) != MCODE_BLOCK_TEXT) continue;
            const char *txt = jstr_or(bv, "text", "");
            if (txt[0]) {
                if (body->len > 0) mcode_str_append_cstr(body, "\n");
                mcode_str_append_cstr(body, txt);
            }
        }
    }
    if (bdoc) yyjson_doc_free(bdoc);
}

static void build_thread_body_from_memory(const mcode_thread *t, mcode_str *out) {
    if (!t || !out) return;
    for (int ti = 0; ti < t->turn_count; ++ti) {
        const mcode_turn *tr = &t->turns[ti];
        const char *pr = mcode_str_cstr(&tr->prompt);
        if (pr[0]) {
            if (out->len > 0) mcode_str_append_cstr(out, "\n");
            mcode_str_append_cstr(out, pr);
        }
        for (int bi = 0; bi < tr->block_count; ++bi) {
            if (tr->blocks[bi].kind != MCODE_BLOCK_TEXT) continue;
            const char *txt = mcode_str_cstr(&tr->blocks[bi].text);
            if (txt[0]) {
                if (out->len > 0) mcode_str_append_cstr(out, "\n");
                mcode_str_append_cstr(out, txt);
            }
        }
    }
}

static void build_thread_body_from_db(sqlite3 *db, const char *thread_id, mcode_str *out) {
    if (!db || !thread_id || !thread_id[0] || !out) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT prompt, blocks_json FROM turns WHERE thread_id = ?1 ORDER BY turn_index ASC;",
            -1, &st, NULL) != SQLITE_OK) {
        return;
    }
    sqlite3_bind_text(st, 1, thread_id, -1, SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *pr = col_text_or(st, 0, "");
        if (pr[0]) {
            if (out->len > 0) mcode_str_append_cstr(out, "\n");
            mcode_str_append_cstr(out, pr);
        }
        append_text_blocks_from_json(out, col_text_or(st, 1, "[]"));
    }
    sqlite3_finalize(st);
}

static bool write_thread_fts_row(sqlite3 *db, const char *thread_id, const char *title,
                                 const char *branch, const char *project_name, const char *body) {
    sqlite3_stmt *st_del = NULL;
    sqlite3_stmt *st_ins = NULL;
    bool ok = false;
    if (sqlite3_prepare_v2(db, "DELETE FROM thread_fts WHERE thread_id = ?1;",
                           -1, &st_del, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(
            db,
            "INSERT INTO thread_fts (thread_id, title, branch, project_name, body)"
            " VALUES (?1, ?2, ?3, ?4, ?5);",
            -1, &st_ins, NULL) != SQLITE_OK) {
        app_log_error("SQLite prepare thread_fts for %s failed: %s",
                      thread_id ? thread_id : "", sqlite3_errmsg(db));
        goto cleanup;
    }
    sqlite3_bind_text(st_del, 1, thread_id, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st_del) != SQLITE_DONE) {
        app_log_error("SQLite delete thread_fts for %s failed: %s",
                      thread_id ? thread_id : "", sqlite3_errmsg(db));
        goto cleanup;
    }

    sqlite3_bind_text(st_ins, 1, thread_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st_ins, 2, title ? title : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st_ins, 3, branch ? branch : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st_ins, 4, project_name ? project_name : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st_ins, 5, body ? body : "", -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st_ins) != SQLITE_DONE) {
        app_log_error("SQLite insert thread_fts for %s failed: %s",
                      thread_id ? thread_id : "", sqlite3_errmsg(db));
        goto cleanup;
    }
    ok = true;

cleanup:
    sqlite3_finalize(st_del);
    sqlite3_finalize(st_ins);
    return ok;
}

static bool sync_thread_fts(sqlite3 *db, const mcode_store *store, const mcode_thread *t,
                            bool turns_changed, bool existed) {
    const mcode_project *p = find_project_const(store, t->project_id);
    const char *proj_name = p ? p->name : "";

    if (!turns_changed && existed) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(
                db,
                "SELECT title, branch, project_name, body FROM thread_fts WHERE thread_id = ?1;",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, t->id, -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st) == SQLITE_ROW) {
                const char *ft = col_text_or(st, 0, "");
                const char *fb = col_text_or(st, 1, "");
                const char *fp = col_text_or(st, 2, "");
                if (strcmp(ft, t->title) == 0 && strcmp(fb, t->branch) == 0 &&
                    strcmp(fp, proj_name) == 0) {
                    sqlite3_finalize(st);
                    return true;
                }
                char *body_copy = strdup(col_text_or(st, 3, ""));
                sqlite3_finalize(st);
                if (!body_copy) return false;
                bool ok = write_thread_fts_row(db, t->id, t->title, t->branch, proj_name, body_copy);
                free(body_copy);
                return ok;
            }
            sqlite3_finalize(st);
        }
    }

    mcode_str body;
    mcode_str_init(&body);
    if (t->turns_loaded) {
        build_thread_body_from_memory(t, &body);
    } else {
        build_thread_body_from_db(db, t->id, &body);
    }
    bool ok = write_thread_fts_row(db, t->id, t->title, t->branch, proj_name, mcode_str_cstr(&body));
    mcode_str_free(&body);
    return ok;
}

static sqlite3 *open_store_db(const char *path, bool create_if_needed, bool *out_readonly) {
    if (out_readonly) *out_readonly = false;
    if (!path || !path[0]) return NULL;

    bool exists = false, is_dir = false;
    int64_t size = 0;
    path_stat_info(path, &exists, &is_dir, &size);
    if (is_dir) {
        app_log_error("Mcode state path is a directory: %s", path);
        return NULL;
    }
    if (exists && size > 0 && !is_sqlite_file(path)) {
        app_log_error("Mcode state path is not a valid SQLite database: %s", path);
        return NULL;
    }

    sqlite3 *db = NULL;
    bool readonly = false;
    int flags = create_if_needed ? (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE) : SQLITE_OPEN_READWRITE;
    int rc = sqlite3_open_v2(path, &db, flags, NULL);
    if (rc != SQLITE_OK && !create_if_needed) {
        if (db) { sqlite3_close(db); db = NULL; }
        rc = sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL);
        readonly = true;
    }
    if (rc != SQLITE_OK || !db) {
        app_log_error("Could not open SQLite state DB %s: %s",
                      path, db ? sqlite3_errmsg(db) : "out of memory");
        if (db) sqlite3_close(db);
        return NULL;
    }
    /* SQLite may silently fall back to read-only even when SQLITE_OPEN_READWRITE succeeds. */
    if (!readonly && sqlite3_db_readonly(db, "main") == 1) {
        readonly = true;
    }

    sqlite3_busy_timeout(db, 5000);
    if (!exec_sql(db, "PRAGMA foreign_keys = ON;")) {
        sqlite3_close(db);
        return NULL;
    }
    if (!readonly) {
        if (!exec_sql(db, "PRAGMA journal_mode = WAL;") ||
            !exec_sql(db, "PRAGMA synchronous = NORMAL;")) {
            sqlite3_close(db);
            return NULL;
        }
    }

    bool has_schema = table_exists(db, "app_state");
    if (!has_schema && (!create_if_needed || readonly)) {
        sqlite3_close(db);
        return NULL;
    }
    if (!readonly) {
        static const struct {
            const char *table;
            const char *column;
            const char *alter_sql;
        } k_cols[] = {
            { "threads", "session_fork_pending",
              "ALTER TABLE threads ADD COLUMN session_fork_pending INTEGER NOT NULL DEFAULT 0;" },
            { "threads", "fork_last_turn_id",
              "ALTER TABLE threads ADD COLUMN fork_last_turn_id TEXT NOT NULL DEFAULT '';" },
            { "threads", "revert_before_turn_id",
              "ALTER TABLE threads ADD COLUMN revert_before_turn_id TEXT NOT NULL DEFAULT '';" },
            { "threads", "comparison_id",
              "ALTER TABLE threads ADD COLUMN comparison_id TEXT NOT NULL DEFAULT '';" },
            { "turns", "provider_turn_id",
              "ALTER TABLE turns ADD COLUMN provider_turn_id TEXT NOT NULL DEFAULT '';" },
            { "projects", "android_signing_json",
              "ALTER TABLE projects ADD COLUMN android_signing_json TEXT NOT NULL DEFAULT '';" },
        };
        if (!exec_sql(db, "BEGIN IMMEDIATE;") ||
            !exec_sql(db, MCODE_STORE_SCHEMA_SQL)) {
            (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
            sqlite3_close(db);
            return NULL;
        }
        for (size_t i = 0; i < sizeof k_cols / sizeof k_cols[0]; ++i) {
            if (!table_has_column(db, k_cols[i].table, k_cols[i].column) &&
                !exec_sql(db, k_cols[i].alter_sql)) {
                (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
                sqlite3_close(db);
                return NULL;
            }
        }
        if (!exec_sql(db, "CREATE INDEX IF NOT EXISTS idx_threads_comparison ON threads(comparison_id)"
                          " WHERE comparison_id != '';") ||
            !exec_sql(db, "COMMIT;")) {
            (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
            sqlite3_close(db);
            return NULL;
        }
    } else {
        /* Older read-only databases cannot apply the migration. */
        if (!table_has_column(db, "threads", "comparison_id") &&
            !exec_sql(db, "CREATE TEMP VIEW threads AS"
                          " SELECT *, '' AS comparison_id FROM main.threads;")) {
            sqlite3_close(db);
            return NULL;
        }
        if (!table_has_column(db, "projects", "android_signing_json") &&
            !exec_sql(db, "CREATE TEMP VIEW projects AS"
                          " SELECT *, '' AS android_signing_json FROM main.projects;")) {
            sqlite3_close(db);
            return NULL;
        }
    }

    if (out_readonly) *out_readonly = readonly;
    return db;
}

#define THREAD_HEADER_SELECT_COLS \
    "SELECT id, position, project_id, title, agent, model, reasoning_effort," \
    " speed_mode, permission_mode, auto_approve, workdir, branch," \
    " is_worktree, worktree_base, session_id, state, created_at," \
    " updated_at, scroll_y, scroll_at_bottom, queued_messages_json," \
    " turn_count, last_turn_failed, session_fork_pending," \
    " fork_last_turn_id, revert_before_turn_id, comparison_id FROM threads"

#define SIDEBAR_THREADS " (comparison_id = '' OR comparison_id = id)"

static void fnv1a_bytes(uint64_t *h, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    uint64_t v = *h;
    for (size_t i = 0; i < len; ++i) {
        v ^= (uint64_t)p[i];
        v *= 1099511628211ULL;
    }
    *h = v;
}

static void fnv1a_cstr(uint64_t *h, const char *s) {
    if (s) fnv1a_bytes(h, s, strlen(s));
    unsigned char sep = 0xffu;
    fnv1a_bytes(h, &sep, 1);
}

static void fnv1a_i64(uint64_t *h, int64_t val) {
    fnv1a_bytes(h, &val, sizeof val);
}

/* Hash all persisted thread header columns + project name so save skips untouched
 * threads and avoids clobbering concurrent instances sharing mcode.db. */
static uint64_t thread_header_hash(const mcode_store *store, const mcode_thread *t) {
    uint64_t h = 14695981039346656037ULL;
    if (!t) return h;
    const mcode_project *p = find_project_const(store, t->project_id);
    fnv1a_cstr(&h, t->id);
    fnv1a_i64(&h, t->position);
    fnv1a_cstr(&h, t->project_id);
    fnv1a_cstr(&h, p ? p->name : "");
    fnv1a_cstr(&h, t->title);
    fnv1a_i64(&h, (int64_t)t->agent);
    fnv1a_cstr(&h, t->model);
    fnv1a_cstr(&h, t->reasoning_effort);
    fnv1a_i64(&h, (int64_t)t->speed_mode);
    fnv1a_i64(&h, (int64_t)t->perm_mode);
    fnv1a_cstr(&h, t->workdir);
    fnv1a_cstr(&h, t->branch);
    fnv1a_i64(&h, t->is_worktree ? 1 : 0);
    fnv1a_cstr(&h, t->is_worktree ? t->worktree_base : "");
    fnv1a_cstr(&h, t->session_id);
    fnv1a_i64(&h, t->session_fork_pending ? 1 : 0);
    fnv1a_cstr(&h, t->fork_last_turn_id);
    fnv1a_cstr(&h, t->revert_before_turn_id);
    fnv1a_cstr(&h, t->comparison_id);
    fnv1a_i64(&h, (int64_t)t->state);
    fnv1a_i64(&h, t->created_at);
    fnv1a_i64(&h, t->updated_at);
    if (t->has_scroll_y && isfinite(t->scroll_y) && t->scroll_y >= 0.0f) {
        uint32_t sy_bits = 0;
        float sy = t->scroll_y;
        memcpy(&sy_bits, &sy, sizeof sy_bits);
        fnv1a_i64(&h, 1);
        fnv1a_i64(&h, (int64_t)sy_bits);
        fnv1a_i64(&h, t->scroll_at_bottom ? 1 : 0);
    } else {
        fnv1a_i64(&h, 0);
    }
    fnv1a_i64(&h, t->queued_count);
    for (int i = 0; i < t->queued_count; ++i) {
        const mcode_queued_msg *qm = &t->queued_msgs[i];
        fnv1a_cstr(&h, qm->id);
        fnv1a_cstr(&h, mcode_str_cstr(&qm->text));
        fnv1a_i64(&h, qm->created_at);
        fnv1a_i64(&h, qm->images.count);
        for (int ii = 0; ii < qm->images.count; ++ii) {
            fnv1a_cstr(&h, qm->images.items[ii]);
        }
    }
    return h;
}

static void unpack_thread_header_stmt(const mcode_store *store, sqlite3_stmt *st, mcode_thread *t) {
    memset(t, 0, sizeof *t);
    snprintf(t->id, sizeof t->id, "%s", col_text_or(st, 0, ""));
    if (!t->id[0]) mcode_gen_id(t->id, sizeof t->id, "thr");
    t->position = (int64_t)sqlite3_column_int64(st, 1);
    snprintf(t->project_id, sizeof t->project_id, "%s", col_text_or(st, 2, ""));
    snprintf(t->title, sizeof t->title, "%s", col_text_or(st, 3, "Thread"));
    int ag = sqlite3_column_int(st, 4);
    if (ag < 0 || ag >= APP_AGENT_COUNT) ag = APP_AGENT_CLAUDE;
    t->agent = (app_agent_kind)ag;
    snprintf(t->model, sizeof t->model, "%s", col_text_or(st, 5, ""));
    snprintf(t->reasoning_effort, sizeof t->reasoning_effort, "%s", col_text_or(st, 6, ""));
    t->speed_mode = parse_speed_mode(col_text_or(st, 7, ""));
    apply_permission_mode(t, col_text_or(st, 8, ""), sqlite3_column_int(st, 9) != 0);
    mcode_normalize_path(t->workdir, sizeof t->workdir, col_text_or(st, 10, ""));
    snprintf(t->branch, sizeof t->branch, "%s", col_text_or(st, 11, ""));
    t->is_worktree = (sqlite3_column_int(st, 12) != 0);
    mcode_normalize_path(t->worktree_base, sizeof t->worktree_base, col_text_or(st, 13, ""));
    snprintf(t->session_id, sizeof t->session_id, "%s", col_text_or(st, 14, ""));
    int st_val = sqlite3_column_int(st, 15);
    if (st_val < MCODE_THREAD_ACTIVE || st_val > MCODE_THREAD_SETTLED) st_val = MCODE_THREAD_ACTIVE;
    t->state = (mcode_thread_state)st_val;
    t->db_state = t->state;
    t->created_at = (int64_t)sqlite3_column_int64(st, 16);
    t->updated_at = (int64_t)sqlite3_column_int64(st, 17);
    t->selected_diff_file = -1;
    if (sqlite3_column_type(st, 18) != SQLITE_NULL) {
        double sy = sqlite3_column_double(st, 18);
        if (isfinite(sy) && sy >= 0.0) {
            t->scroll_y = (float)sy;
            t->has_scroll_y = true;
        }
    }
    t->scroll_at_bottom = (sqlite3_column_int(st, 19) != 0);
    if (t->scroll_at_bottom) t->has_scroll_y = true;
    yyjson_doc *qdoc = NULL;
    yyjson_val *qarr = parse_json_str_arr(col_text_or(st, 20, "[]"), &qdoc);
    if (qarr) load_queued_msgs_from_arr(t, qarr);
    if (qdoc) yyjson_doc_free(qdoc);
    t->stored_turn_count = sqlite3_column_int(st, 21);
    if (t->stored_turn_count < 0) t->stored_turn_count = 0;
    t->last_turn_failed = (sqlite3_column_int(st, 22) != 0);
    t->session_fork_pending = (sqlite3_column_int(st, 23) != 0);
    snprintf(t->fork_last_turn_id, sizeof t->fork_last_turn_id, "%s", col_text_or(st, 24, ""));
    snprintf(t->revert_before_turn_id, sizeof t->revert_before_turn_id, "%s", col_text_or(st, 25, ""));
    snprintf(t->comparison_id, sizeof t->comparison_id, "%s", col_text_or(st, 26, ""));
    t->in_db = true;
    t->turns_loaded = false;
    t->turns_dirty = false;
    t->saved_header_hash = thread_header_hash(store, t);
}

static mcode_thread *insert_thread_sorted(mcode_store *store, const mcode_thread *row) {
    if (!store || !row) return NULL;
    if (store->thread_count >= store->thread_cap) {
        int nc = store->thread_cap ? store->thread_cap * 2 : 16;
        mcode_thread *grown = realloc(store->threads, (size_t)nc * sizeof *grown);
        if (!grown) return NULL;
        store->threads = grown;
        store->thread_cap = nc;
    }
    int lo = 0, hi = store->thread_count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (store->threads[mid].position < row->position ||
            (store->threads[mid].position == row->position &&
             strcmp(store->threads[mid].id, row->id) <= 0)) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo < store->thread_count) {
        memmove(&store->threads[lo + 1], &store->threads[lo],
                (size_t)(store->thread_count - lo) * sizeof store->threads[0]);
    }
    store->threads[lo] = *row;
    store->thread_count++;
    return &store->threads[lo];
}

bool mcode_store_load_comparison_runs(mcode_store *store, const char *comparison_id) {
    if (!store->db || !comparison_id[0]) return true;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(store->db, THREAD_HEADER_SELECT_COLS
                          " WHERE comparison_id = ?1 AND comparison_id != '' ORDER BY position;",
                          -1, &st, NULL) != SQLITE_OK) return false;
    if (sqlite3_bind_text(st, 1, comparison_id, -1, SQLITE_TRANSIENT) != SQLITE_OK) {
        sqlite3_finalize(st);
        return false;
    }
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const char *id = col_text_or(st, 0, "");
        if (mcode_store_find_thread(store, id) ||
            id_list_contains(store->deleted_thread_ids, store->deleted_thread_count, id)) continue;
        mcode_thread row;
        unpack_thread_header_stmt(store, st, &row);
        if (!insert_thread_sorted(store, &row)) {
            mcode_thread_free(&row);
            break;
        }
    }
    sqlite3_finalize(st);
    return rc == SQLITE_DONE;
}

static bool load_visible_comparison_runs(mcode_store *store) {
    for (int i = 0; i < store->thread_count; ++i) {
        const mcode_thread *t = &store->threads[i];
        if (t->comparison_id[0] && !mcode_thread_is_comparison_child(t) &&
            !mcode_store_load_comparison_runs(store, t->comparison_id)) return false;
    }
    return true;
}

static bool hydrate_thread_turns_from_db(sqlite3 *db, mcode_thread *thread) {
    if (!db || !thread) return false;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT prompt, prompt_images_json, created_at, duration_sec,"
            " failed, steered, input_tokens, output_tokens, cached_tokens,"
            " context_tokens, context_window, cost_usd, checkpoint_tree,"
            " plan_title, plan_steps_json, blocks_json, provider_turn_id"
            " FROM turns WHERE thread_id = ?1 ORDER BY turn_index ASC;",
            -1, &st, NULL) != SQLITE_OK) {
        app_log_error("SQLite prepare turns for %s failed: %s", thread->id, sqlite3_errmsg(db));
        return false;
    }
    sqlite3_bind_text(st, 1, thread->id, -1, SQLITE_TRANSIENT);

    for (int i = 0; i < thread->turn_count; ++i) mcode_turn_free(&thread->turns[i]);
    free(thread->turns);
    thread->turns = NULL;
    thread->turn_count = 0;
    thread->turn_cap = 0;

    int rc;
    bool ok = true;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        mcode_turn *turn = mcode_thread_add_turn(thread, col_text_or(st, 0, ""));
        if (!turn) { ok = false; break; }

        yyjson_doc *idoc = NULL;
        yyjson_val *iarr = parse_json_str_arr(col_text_or(st, 1, "[]"), &idoc);
        if (iarr) load_image_list_from_json(&turn->prompt_images, iarr);
        if (idoc) yyjson_doc_free(idoc);

        turn->created_at = (int64_t)sqlite3_column_int64(st, 2);
        turn->duration_sec = (float)sqlite3_column_double(st, 3);
        turn->failed = (sqlite3_column_int(st, 4) != 0);
        turn->steered = (sqlite3_column_int(st, 5) != 0);
        turn->input_tokens = (int64_t)sqlite3_column_int64(st, 6);
        turn->output_tokens = (int64_t)sqlite3_column_int64(st, 7);
        turn->cached_tokens = (int64_t)sqlite3_column_int64(st, 8);
        turn->context_tokens = (int64_t)sqlite3_column_int64(st, 9);
        turn->context_window = (int64_t)sqlite3_column_int64(st, 10);
        turn->cost_usd = sqlite3_column_double(st, 11);
        snprintf(turn->checkpoint_tree, sizeof turn->checkpoint_tree, "%s", col_text_or(st, 12, ""));
        snprintf(turn->plan_title, sizeof turn->plan_title, "%s", col_text_or(st, 13, ""));

        yyjson_doc *pdoc = NULL;
        yyjson_val *parr = parse_json_str_arr(col_text_or(st, 14, "[]"), &pdoc);
        if (parr) load_plan_steps_from_arr(turn, parr);
        if (pdoc) yyjson_doc_free(pdoc);

        yyjson_doc *bdoc = NULL;
        yyjson_val *barr = parse_json_str_arr(col_text_or(st, 15, "[]"), &bdoc);
        if (barr) load_blocks_from_arr(turn, barr);
        if (bdoc) yyjson_doc_free(bdoc);
        snprintf(turn->provider_turn_id, sizeof turn->provider_turn_id, "%s", col_text_or(st, 16, ""));
    }
    if (rc != SQLITE_DONE) {
        app_log_error("SQLite read turns for %s failed: %s", thread->id, sqlite3_errmsg(db));
        ok = false;
    }
    sqlite3_finalize(st);
    if (!ok) {
        for (int i = 0; i < thread->turn_count; ++i) mcode_turn_free(&thread->turns[i]);
        free(thread->turns);
        thread->turns = NULL;
        thread->turn_count = 0;
        thread->turn_cap = 0;
        thread->turns_loaded = false;
        thread->turns_dirty = false;
        return false;
    }

    thread->turns_loaded = true;
    thread->turns_dirty = false;
    thread->stored_turn_count = thread->turn_count;
    thread->last_turn_failed = (thread->turn_count > 0 && thread->turns[thread->turn_count - 1].failed);
    return true;
}

static void evict_cold_turns(mcode_store *store, const mcode_thread *keep) {
    if (!store || !store->db) return;
    for (;;) {
        int loaded_count = 0;
        int victim_idx = -1;
        uint64_t oldest_seq = UINT64_MAX;
        for (int i = 0; i < store->thread_count; ++i) {
            const mcode_thread *t = &store->threads[i];
            if (!t->turns_loaded) continue;
            ++loaded_count;
            if (t == keep) continue;
            if (!t->in_db || t->turns_dirty || t->active_run || t->title_run) continue;
            if (strcmp(t->id, store->selected_thread_id) == 0) continue;
            if (t->last_turn_access_seq < oldest_seq) {
                oldest_seq = t->last_turn_access_seq;
                victim_idx = i;
            }
        }
        if (loaded_count <= MCODE_MAX_LOADED_TURN_THREADS || victim_idx < 0) break;
        mcode_thread *v = &store->threads[victim_idx];
        v->stored_turn_count = v->turn_count;
        v->last_turn_failed = (v->turn_count > 0 && v->turns[v->turn_count - 1].failed);
        for (int ti = 0; ti < v->turn_count; ++ti) mcode_turn_free(&v->turns[ti]);
        free(v->turns);
        v->turns = NULL;
        v->turn_count = 0;
        v->turn_cap = 0;
        v->turns_loaded = false;
    }
}

bool mcode_store_ensure_turns_loaded(mcode_store *store, mcode_thread *thread) {
    if (!thread) return false;
    if (thread->turns_loaded) {
        if (store) thread->last_turn_access_seq = ++store->turn_access_seq;
        return true;
    }
    if (!store || !store->db || !thread->in_db) {
        if (mcode_thread_is_remote(thread) && !thread->is_draft && !thread->remote_hydrated) {
            return false;
        }
        thread->turns_loaded = true;
        return true;
    }
    if (!hydrate_thread_turns_from_db(store->db, thread)) return false;
    thread->last_turn_access_seq = ++store->turn_access_seq;
    evict_cold_turns(store, thread);
    return true;
}

static bool refresh_db_counts(mcode_store *store, sqlite3 *db) {
    if (!store || !db) return false;
    for (int i = 0; i < store->project_count; ++i) {
        store->projects[i].total_open_threads = 0;
    }
    store->total_settled_threads = 0;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT project_id, state, COUNT(*) FROM threads"
            " WHERE" SIDEBAR_THREADS " GROUP BY project_id, state;",
            -1, &st, NULL) != SQLITE_OK) {
        return false;
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *pid = col_text_or(st, 0, "");
        int state = sqlite3_column_int(st, 1);
        int cnt = sqlite3_column_int(st, 2);
        if (id_list_contains(store->deleted_project_ids, store->deleted_project_count, pid)) continue;
        if (state == MCODE_THREAD_SETTLED) {
            store->total_settled_threads += cnt;
        } else {
            mcode_project *p = mcode_store_find_project(store, pid);
            if (p) p->total_open_threads += cnt;
        }
    }
    sqlite3_finalize(st);
    return true;
}

mcode_thread *mcode_store_find_or_load_thread(mcode_store *store, const char *id) {
    if (!store || !id || !id[0]) return NULL;
    mcode_thread *existing = mcode_store_find_thread(store, id);
    if (existing) return existing;
    if (!store->db) return NULL;
    if (id_list_contains(store->deleted_thread_ids, store->deleted_thread_count, id)) return NULL;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(store->db, THREAD_HEADER_SELECT_COLS " WHERE id = ?1;",
                           -1, &st, NULL) != SQLITE_OK) {
        return NULL;
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
    mcode_thread *inserted = NULL;
    if (sqlite3_step(st) == SQLITE_ROW) {
        mcode_thread row;
        unpack_thread_header_stmt(store, st, &row);
        if (id_list_contains(store->deleted_project_ids, store->deleted_project_count, row.project_id)) {
            mcode_thread_free(&row);
        } else {
            inserted = insert_thread_sorted(store, &row);
            if (!inserted) mcode_thread_free(&row);
        }
    }
    sqlite3_finalize(st);
    return inserted;
}

int mcode_store_project_unloaded_open_count(const mcode_store *store, const char *project_id) {
    if (!store || !project_id || !project_id[0]) return 0;
    const mcode_project *p = find_project_const(store, project_id);
    if (!p || p->total_open_threads <= 0) return 0;
    int loaded_persisted = 0;
    for (int i = 0; i < store->thread_count; ++i) {
        const mcode_thread *t = &store->threads[i];
        if (t->is_draft || !t->in_db || mcode_thread_is_comparison_child(t)) continue;
        if (t->db_state == MCODE_THREAD_SETTLED) continue;
        if (strcmp(t->project_id, project_id) == 0) ++loaded_persisted;
    }
    int rem = p->total_open_threads - loaded_persisted;
    return rem > 0 ? rem : 0;
}

int mcode_store_unloaded_settled_count(const mcode_store *store) {
    if (!store || store->total_settled_threads <= 0) return 0;
    int loaded_persisted = 0;
    for (int i = 0; i < store->thread_count; ++i) {
        const mcode_thread *t = &store->threads[i];
        if (t->is_draft || !t->in_db || mcode_thread_is_comparison_child(t)) continue;
        if (t->db_state == MCODE_THREAD_SETTLED) ++loaded_persisted;
    }
    int rem = store->total_settled_threads - loaded_persisted;
    return rem > 0 ? rem : 0;
}

int mcode_store_load_more_project_threads(mcode_store *store, const char *project_id, int page_size) {
    if (!store || !store->db || !project_id || !project_id[0]) return 0;
    if (page_size <= 0) page_size = MCODE_THREADS_PAGE_SIZE;
    mcode_project *p = mcode_store_find_project(store, project_id);
    if (!p || p->open_cursor_exhausted) return 0;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(
            store->db,
            THREAD_HEADER_SELECT_COLS
            " WHERE project_id = ?1 AND state != 2"
            " AND (position < ?2 OR (position = ?2 AND id < ?3)) AND" SIDEBAR_THREADS
            " ORDER BY position DESC, id DESC LIMIT ?4;",
            -1, &st, NULL) != SQLITE_OK) {
        return 0;
    }

    int added = 0;
    while (added < page_size && !p->open_cursor_exhausted) {
        int batch_limit = page_size - added;
        if (batch_limit < 16) batch_limit = 16;
        sqlite3_reset(st);
        sqlite3_clear_bindings(st);
        sqlite3_bind_text(st, 1, project_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)p->open_cursor_pos);
        sqlite3_bind_text(st, 3, p->open_cursor_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 4, batch_limit);

        int fetched = 0;
        while (sqlite3_step(st) == SQLITE_ROW) {
            ++fetched;
            int64_t pos = (int64_t)sqlite3_column_int64(st, 1);
            const char *tid = col_text_or(st, 0, "");
            if (pos < p->open_cursor_pos ||
                (pos == p->open_cursor_pos &&
                 (!p->open_cursor_id[0] || strcmp(tid, p->open_cursor_id) < 0))) {
                p->open_cursor_pos = pos;
                snprintf(p->open_cursor_id, sizeof p->open_cursor_id, "%s", tid);
            }
            if (!tid[0] || mcode_store_find_thread(store, tid) ||
                id_list_contains(store->deleted_thread_ids, store->deleted_thread_count, tid)) {
                continue;
            }
            mcode_thread row;
            unpack_thread_header_stmt(store, st, &row);
            if (insert_thread_sorted(store, &row)) {
                ++added;
            } else {
                mcode_thread_free(&row);
                p->open_cursor_exhausted = true;
                break;
            }
        }
        if (fetched < batch_limit) p->open_cursor_exhausted = true;
    }
    sqlite3_finalize(st);
    if (added > 0) store->revision++;
    return added;
}

int mcode_store_load_more_settled_threads(mcode_store *store, int page_size) {
    if (!store || !store->db || store->settled_cursor_exhausted) return 0;
    if (page_size <= 0) page_size = MCODE_THREADS_PAGE_SIZE;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(
            store->db,
            THREAD_HEADER_SELECT_COLS
            " WHERE state = 2"
            " AND (position < ?1 OR (position = ?1 AND id < ?2)) AND" SIDEBAR_THREADS
            " ORDER BY position DESC, id DESC LIMIT ?3;",
            -1, &st, NULL) != SQLITE_OK) {
        return 0;
    }

    int added = 0;
    while (added < page_size && !store->settled_cursor_exhausted) {
        int batch_limit = page_size - added;
        if (batch_limit < 16) batch_limit = 16;
        sqlite3_reset(st);
        sqlite3_clear_bindings(st);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)store->settled_cursor_pos);
        sqlite3_bind_text(st, 2, store->settled_cursor_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 3, batch_limit);

        int fetched = 0;
        while (sqlite3_step(st) == SQLITE_ROW) {
            ++fetched;
            int64_t pos = (int64_t)sqlite3_column_int64(st, 1);
            const char *tid = col_text_or(st, 0, "");
            if (pos < store->settled_cursor_pos ||
                (pos == store->settled_cursor_pos &&
                 (!store->settled_cursor_id[0] || strcmp(tid, store->settled_cursor_id) < 0))) {
                store->settled_cursor_pos = pos;
                snprintf(store->settled_cursor_id, sizeof store->settled_cursor_id, "%s", tid);
            }
            const char *pid = col_text_or(st, 2, "");
            if (!tid[0] || mcode_store_find_thread(store, tid) ||
                id_list_contains(store->deleted_thread_ids, store->deleted_thread_count, tid) ||
                id_list_contains(store->deleted_project_ids, store->deleted_project_count, pid)) {
                continue;
            }
            mcode_thread row;
            unpack_thread_header_stmt(store, st, &row);
            if (insert_thread_sorted(store, &row)) {
                ++added;
            } else {
                mcode_thread_free(&row);
                store->settled_cursor_exhausted = true;
                break;
            }
        }
        if (fetched < batch_limit) store->settled_cursor_exhausted = true;
    }
    sqlite3_finalize(st);
    if (added > 0) store->revision++;
    return added;
}

static bool build_fts5_query(const char *raw, mcode_str *out) {
    if (!raw || !out) return false;
    mcode_str_clear(out);
    const char *p = raw;
    int tokens = 0;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) ++p;
        if (!*p) break;
        const char *start = p;
        bool has_word_char = false;
        while (*p && !isspace((unsigned char)*p)) {
            unsigned char c = (unsigned char)*p;
            if (isalnum(c) || c >= 0x80) has_word_char = true;
            ++p;
        }
        if (!has_word_char) continue;
        if (tokens > 0) mcode_str_append_cstr(out, " ");
        mcode_str_append_cstr(out, "\"");
        for (const char *q = start; q < p; ++q) {
            unsigned char c = (unsigned char)*q;
            if (c < 0x20) continue;
            if (c == '"') mcode_str_append_cstr(out, "\"\"");
            else mcode_str_append(out, q, 1);
        }
        mcode_str_append_cstr(out, "\"*");
        ++tokens;
    }
    return tokens > 0;
}

int mcode_store_search_threads(mcode_store *store, const char *query,
                               char (*out_ids)[MCODE_ID_MAX], int max_out) {
    if (!store || !query || !query[0] || !out_ids || max_out <= 0) return 0;
    int count = 0;

    if (store->db) {
        mcode_str fts_q;
        mcode_str_init(&fts_q);
        if (build_fts5_query(query, &fts_q)) {
            sqlite3_stmt *st = NULL;
            if (sqlite3_prepare_v2(
                    store->db,
                    "SELECT COALESCE(NULLIF(t.comparison_id, ''), t.id), t.project_id"
                    " FROM thread_fts f"
                    " JOIN threads t ON t.id = f.thread_id"
                    " LEFT JOIN projects p ON p.id = t.project_id"
                    " WHERE thread_fts MATCH ?1"
                    " GROUP BY 1, 2"
                    " ORDER BY MAX(CASE"
                    "   WHEN LOWER(COALESCE(p.name, '')) = LOWER(?3) THEN 3"
                    "   WHEN INSTR(LOWER(COALESCE(p.name, '')), LOWER(?3)) = 1 THEN 2"
                    "   WHEN INSTR(LOWER(COALESCE(p.name, '')), LOWER(?3)) > 0 THEN 1"
                    "   ELSE 0 END) DESC,"
                    "   MAX(t.position) DESC"
                    " LIMIT ?2;",
                    -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, mcode_str_cstr(&fts_q), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(st, 2, max_out);
                sqlite3_bind_text(st, 3, query, -1, SQLITE_TRANSIENT);
                while (count < max_out && sqlite3_step(st) == SQLITE_ROW) {
                    const char *tid = col_text_or(st, 0, "");
                    const char *pid = col_text_or(st, 1, "");
                    if (!tid[0]) continue;
                    if (id_list_contains(store->deleted_thread_ids, store->deleted_thread_count, tid)) continue;
                    if (id_list_contains(store->deleted_project_ids, store->deleted_project_count, pid)) continue;
                    if (id_list_contains(out_ids, count, tid)) continue;
                    if (mcode_store_find_or_load_thread(store, tid)) {
                        snprintf(out_ids[count++], MCODE_ID_MAX, "%s", tid);
                    }
                }
                sqlite3_finalize(st);
            }
        }
        mcode_str_free(&fts_q);
    }

    /* Supplement with unsaved/dirty in-memory threads and mid-word metadata matches. */
    for (int i = store->thread_count - 1; i >= 0 && count < max_out; --i) {
        const mcode_thread *t = &store->threads[i];
        if (t->is_draft) continue;
        const char *id = t->comparison_id[0] ? t->comparison_id : t->id;
        if (id_list_contains(out_ids, count, id)) continue;
        const mcode_project *p = find_project_const(store, t->project_id);
        bool matched = contains_icase(t->title, query) ||
                       (t->branch[0] && contains_icase(t->branch, query)) ||
                       (p && contains_icase(p->name, query));
        if (!matched && (!t->in_db || t->turns_dirty) && t->turns_loaded) {
            for (int ti = 0; ti < t->turn_count && !matched; ++ti) {
                const mcode_turn *tr = &t->turns[ti];
                if (tr->prompt.len > 0 && contains_icase(mcode_str_cstr(&tr->prompt), query)) {
                    matched = true;
                    break;
                }
                for (int bi = 0; bi < tr->block_count; ++bi) {
                    if (tr->blocks[bi].kind == MCODE_BLOCK_TEXT &&
                        tr->blocks[bi].text.len > 0 &&
                        contains_icase(mcode_str_cstr(&tr->blocks[bi].text), query)) {
                        matched = true;
                        break;
                    }
                }
            }
        }
        if (matched) {
            snprintf(out_ids[count++], MCODE_ID_MAX, "%s", id);
        }
    }
    return count;
}

static void add_usage_row(mcode_usage_row *dst, int64_t in_tok, int64_t out_tok,
                          int64_t cached_tok, double cost, double dur, int turns, int threads) {
    dst->input_tokens += in_tok;
    dst->output_tokens += out_tok;
    dst->cached_tokens += cached_tok;
    dst->cost_usd += cost;
    if (dur > 0.0) dst->duration_sec += dur;
    dst->turns += turns;
    dst->threads += threads;
}

bool mcode_store_query_usage_totals(mcode_store *store, int64_t today_start,
                                    int64_t week_start, mcode_usage_totals *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!store) return false;

    if (store->db) {
        sqlite3 *db = store->db;
        sqlite3_stmt *st_skip = NULL;
        sqlite3_stmt *st_skip_proj = NULL;
        sqlite3_stmt *st_agg = NULL;
        if (exec_sql(db, "CREATE TEMP TABLE IF NOT EXISTS _skip_usage_threads (id TEXT PRIMARY KEY);"
                         "DELETE FROM _skip_usage_threads;") &&
            sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO _skip_usage_threads (id) VALUES (?1);",
                               -1, &st_skip, NULL) == SQLITE_OK &&
            sqlite3_prepare_v2(
                db,
                "INSERT OR IGNORE INTO _skip_usage_threads (id)"
                " SELECT id FROM threads WHERE project_id = ?1;",
                -1, &st_skip_proj, NULL) == SQLITE_OK) {
            for (int i = 0; i < store->deleted_thread_count; ++i) {
                sqlite3_reset(st_skip);
                sqlite3_bind_text(st_skip, 1, store->deleted_thread_ids[i], -1, SQLITE_TRANSIENT);
                (void)sqlite3_step(st_skip);
            }
            for (int i = 0; i < store->deleted_project_count; ++i) {
                sqlite3_reset(st_skip_proj);
                sqlite3_bind_text(st_skip_proj, 1, store->deleted_project_ids[i], -1, SQLITE_TRANSIENT);
                (void)sqlite3_step(st_skip_proj);
            }
            for (int i = 0; i < store->thread_count; ++i) {
                const mcode_thread *t = &store->threads[i];
                if (t->in_db && t->turns_dirty) {
                    sqlite3_reset(st_skip);
                    sqlite3_bind_text(st_skip, 1, t->id, -1, SQLITE_TRANSIENT);
                    (void)sqlite3_step(st_skip);
                }
            }

            const char *agg_sql =
                "SELECT th.agent,"
                " COALESCE(SUM(tr.input_tokens), 0),"
                " COALESCE(SUM(tr.output_tokens), 0),"
                " COALESCE(SUM(tr.cached_tokens), 0),"
                " COALESCE(SUM(tr.cost_usd), 0.0),"
                " COALESCE(SUM(CASE WHEN tr.duration_sec > 0 THEN tr.duration_sec ELSE 0 END), 0.0),"
                " COUNT(*),"
                " COUNT(DISTINCT tr.thread_id),"
                " COALESCE(SUM(CASE WHEN (CASE WHEN tr.created_at > 0 THEN tr.created_at ELSE th.updated_at END) >= ?2 THEN tr.input_tokens ELSE 0 END), 0),"
                " COALESCE(SUM(CASE WHEN (CASE WHEN tr.created_at > 0 THEN tr.created_at ELSE th.updated_at END) >= ?2 THEN tr.output_tokens ELSE 0 END), 0),"
                " COALESCE(SUM(CASE WHEN (CASE WHEN tr.created_at > 0 THEN tr.created_at ELSE th.updated_at END) >= ?2 THEN tr.cached_tokens ELSE 0 END), 0),"
                " COALESCE(SUM(CASE WHEN (CASE WHEN tr.created_at > 0 THEN tr.created_at ELSE th.updated_at END) >= ?2 THEN tr.cost_usd ELSE 0.0 END), 0.0),"
                " COALESCE(SUM(CASE WHEN (CASE WHEN tr.created_at > 0 THEN tr.created_at ELSE th.updated_at END) >= ?2 AND tr.duration_sec > 0 THEN tr.duration_sec ELSE 0 END), 0.0),"
                " COALESCE(SUM(CASE WHEN (CASE WHEN tr.created_at > 0 THEN tr.created_at ELSE th.updated_at END) >= ?2 THEN 1 ELSE 0 END), 0),"
                " COUNT(DISTINCT CASE WHEN (CASE WHEN tr.created_at > 0 THEN tr.created_at ELSE th.updated_at END) >= ?2 THEN tr.thread_id END),"
                " COALESCE(SUM(CASE WHEN (CASE WHEN tr.created_at > 0 THEN tr.created_at ELSE th.updated_at END) >= ?1 THEN tr.input_tokens ELSE 0 END), 0),"
                " COALESCE(SUM(CASE WHEN (CASE WHEN tr.created_at > 0 THEN tr.created_at ELSE th.updated_at END) >= ?1 THEN tr.output_tokens ELSE 0 END), 0),"
                " COALESCE(SUM(CASE WHEN (CASE WHEN tr.created_at > 0 THEN tr.created_at ELSE th.updated_at END) >= ?1 THEN tr.cached_tokens ELSE 0 END), 0),"
                " COALESCE(SUM(CASE WHEN (CASE WHEN tr.created_at > 0 THEN tr.created_at ELSE th.updated_at END) >= ?1 THEN tr.cost_usd ELSE 0.0 END), 0.0),"
                " COALESCE(SUM(CASE WHEN (CASE WHEN tr.created_at > 0 THEN tr.created_at ELSE th.updated_at END) >= ?1 AND tr.duration_sec > 0 THEN tr.duration_sec ELSE 0 END), 0.0),"
                " COALESCE(SUM(CASE WHEN (CASE WHEN tr.created_at > 0 THEN tr.created_at ELSE th.updated_at END) >= ?1 THEN 1 ELSE 0 END), 0),"
                " COUNT(DISTINCT CASE WHEN (CASE WHEN tr.created_at > 0 THEN tr.created_at ELSE th.updated_at END) >= ?1 THEN tr.thread_id END)"
                " FROM turns tr"
                " JOIN threads th ON th.id = tr.thread_id"
                " WHERE tr.thread_id NOT IN (SELECT id FROM _skip_usage_threads)"
                " GROUP BY th.agent;";

            if (sqlite3_prepare_v2(db, agg_sql, -1, &st_agg, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(st_agg, 1, (sqlite3_int64)today_start);
                sqlite3_bind_int64(st_agg, 2, (sqlite3_int64)week_start);
                while (sqlite3_step(st_agg) == SQLITE_ROW) {
                    int ag = sqlite3_column_int(st_agg, 0);
                    if (ag < 0 || ag >= APP_AGENT_COUNT) ag = 0;
                    static const int scope_order[3] = { 2, 1, 0 }; /* All, 7d, Today */
                    for (int k = 0; k < 3; ++k) {
                        int base = 1 + k * 7;
                        int s = scope_order[k];
                        int64_t in_t = (int64_t)sqlite3_column_int64(st_agg, base + 0);
                        int64_t out_t = (int64_t)sqlite3_column_int64(st_agg, base + 1);
                        int64_t c_t = (int64_t)sqlite3_column_int64(st_agg, base + 2);
                        double cost = sqlite3_column_double(st_agg, base + 3);
                        double dur = sqlite3_column_double(st_agg, base + 4);
                        int turns = sqlite3_column_int(st_agg, base + 5);
                        int thrs = sqlite3_column_int(st_agg, base + 6);
                        add_usage_row(&out->scopes[s].total, in_t, out_t, c_t, cost, dur, turns, thrs);
                        add_usage_row(&out->scopes[s].by_agent[ag], in_t, out_t, c_t, cost, dur, turns, thrs);
                    }
                }
            }
        }
        sqlite3_finalize(st_agg);
        sqlite3_finalize(st_skip_proj);
        sqlite3_finalize(st_skip);
        (void)sqlite3_exec(db, "DELETE FROM _skip_usage_threads;", NULL, NULL, NULL);
    }

    /* Include unsaved / live-dirty in-memory threads */
    for (int i = 0; i < store->thread_count; ++i) {
        const mcode_thread *t = &store->threads[i];
        if (store->db && t->in_db && !t->turns_dirty) continue;
        if (!t->turns_loaded) continue;
        int ag = (int)t->agent;
        if (ag < 0 || ag >= APP_AGENT_COUNT) ag = 0;
        bool in_scope[3] = { false, false, false };
        for (int ti = 0; ti < t->turn_count; ++ti) {
            const mcode_turn *tr = &t->turns[ti];
            int64_t ts = tr->created_at > 0 ? tr->created_at : t->updated_at;
            add_usage_row(&out->scopes[2].total, tr->input_tokens, tr->output_tokens,
                          tr->cached_tokens, tr->cost_usd, tr->duration_sec, 1, 0);
            add_usage_row(&out->scopes[2].by_agent[ag], tr->input_tokens, tr->output_tokens,
                          tr->cached_tokens, tr->cost_usd, tr->duration_sec, 1, 0);
            in_scope[2] = true;
            if (ts >= week_start) {
                add_usage_row(&out->scopes[1].total, tr->input_tokens, tr->output_tokens,
                              tr->cached_tokens, tr->cost_usd, tr->duration_sec, 1, 0);
                add_usage_row(&out->scopes[1].by_agent[ag], tr->input_tokens, tr->output_tokens,
                              tr->cached_tokens, tr->cost_usd, tr->duration_sec, 1, 0);
                in_scope[1] = true;
            }
            if (ts >= today_start) {
                add_usage_row(&out->scopes[0].total, tr->input_tokens, tr->output_tokens,
                              tr->cached_tokens, tr->cost_usd, tr->duration_sec, 1, 0);
                add_usage_row(&out->scopes[0].by_agent[ag], tr->input_tokens, tr->output_tokens,
                              tr->cached_tokens, tr->cost_usd, tr->duration_sec, 1, 0);
                in_scope[0] = true;
            }
        }
        for (int s = 0; s < 3; ++s) {
            if (in_scope[s]) {
                out->scopes[s].total.threads += 1;
                out->scopes[s].by_agent[ag].threads += 1;
            }
        }
    }
    return true;
}

static bool load_store_from_db(mcode_store *store, const char *path) {
    bool readonly = false;
    sqlite3 *db = open_store_db(path, false, &readonly);
    if (!db) return false;

    mcode_store tmp;
    mcode_store_init(&tmp);
    tmp.db = db;

    sqlite3_stmt *st_app = NULL;
    sqlite3_stmt *st_proj = NULL;
    sqlite3_stmt *st_rem_col = NULL;
    sqlite3_stmt *st_snip = NULL;
    sqlite3_stmt *st_max = NULL;
    sqlite3_stmt *st_proj_thr = NULL;
    sqlite3_stmt *st_settled = NULL;
    sqlite3_stmt *st_orphan = NULL;
    sqlite3_stmt *st_sel = NULL;
    bool in_tx = false;
    bool ok = false;

    if (!exec_sql(db, "BEGIN DEFERRED;")) goto cleanup;
    in_tx = true;

    if (sqlite3_prepare_v2(
            db,
            "SELECT selected_project_id, selected_thread_id, default_project_dir,"
            " sidebar_ratio, diff_ratio, right_split_ratio, terminal_ratio,"
            " show_sidebar, show_diff_panel, show_terminal_panel,"
            " diff_inline_mode, settled_expanded, changes_expanded, files_expanded"
            " FROM app_state WHERE id = 1;",
            -1, &st_app, NULL) != SQLITE_OK) {
        app_log_error("SQLite prepare app_state failed: %s", sqlite3_errmsg(db));
        goto cleanup;
    }
    int rc = sqlite3_step(st_app);
    if (rc == SQLITE_ROW) {
        snprintf(tmp.selected_project_id, sizeof tmp.selected_project_id, "%s",
                 col_text_or(st_app, 0, ""));
        snprintf(tmp.selected_thread_id, sizeof tmp.selected_thread_id, "%s",
                 col_text_or(st_app, 1, ""));
        mcode_normalize_path(tmp.default_project_dir, sizeof tmp.default_project_dir,
                             col_text_or(st_app, 2, ""));
        float sr = (float)sqlite3_column_double(st_app, 3);
        float dr = (float)sqlite3_column_double(st_app, 4);
        float rsr = (float)sqlite3_column_double(st_app, 5);
        float tr = (float)sqlite3_column_double(st_app, 6);
        if (sr >= 0.10f && sr <= 0.45f) tmp.sidebar_ratio = sr;
        if (dr >= 0.30f && dr <= 0.88f) tmp.diff_ratio = dr;
        if (rsr >= 0.12f && rsr <= 0.88f) tmp.right_split_ratio = rsr;
        if (tr >= 0.35f && tr <= 0.88f) tmp.terminal_ratio = tr;
        tmp.show_sidebar = (sqlite3_column_int(st_app, 7) != 0);
        tmp.show_diff_panel = (sqlite3_column_int(st_app, 8) != 0);
        tmp.show_terminal_panel = (sqlite3_column_int(st_app, 9) != 0);
        tmp.diff_inline_mode = (sqlite3_column_int(st_app, 10) != 0);
        tmp.settled_expanded = (sqlite3_column_int(st_app, 11) != 0);
        tmp.changes_expanded = (sqlite3_column_int(st_app, 12) != 0);
        tmp.files_expanded = (sqlite3_column_int(st_app, 13) != 0);
    } else if (rc != SQLITE_DONE) {
        app_log_error("SQLite read app_state failed: %s", sqlite3_errmsg(db));
        goto cleanup;
    }

    if (sqlite3_prepare_v2(
            db,
            "SELECT id, name, path, default_branch, remote_url, is_git_repo,"
            " collapsed, custom_instructions, env_vars, mcp_config_path, actions_json,"
            " android_signing_json"
            " FROM projects ORDER BY position ASC;",
            -1, &st_proj, NULL) != SQLITE_OK) {
        app_log_error("SQLite prepare projects failed: %s", sqlite3_errmsg(db));
        goto cleanup;
    }
    while ((rc = sqlite3_step(st_proj)) == SQLITE_ROW) {
        const char *ppath = col_text_or(st_proj, 2, "");
        if (!ppath[0]) continue;
        if (tmp.project_count >= tmp.project_cap) {
            int nc = tmp.project_cap ? tmp.project_cap * 2 : 8;
            mcode_project *grown = realloc(tmp.projects, (size_t)nc * sizeof *grown);
            if (!grown) goto cleanup;
            tmp.projects = grown;
            tmp.project_cap = nc;
        }
        mcode_project *p = &tmp.projects[tmp.project_count++];
        memset(p, 0, sizeof *p);
        snprintf(p->id, sizeof p->id, "%s", col_text_or(st_proj, 0, ""));
        if (!p->id[0]) mcode_gen_id(p->id, sizeof p->id, "proj");
        snprintf(p->name, sizeof p->name, "%s", col_text_or(st_proj, 1, "Project"));
        mcode_normalize_path(p->path, sizeof p->path, ppath);
        snprintf(p->default_branch, sizeof p->default_branch, "%s", col_text_or(st_proj, 3, ""));
        snprintf(p->remote_url, sizeof p->remote_url, "%s", col_text_or(st_proj, 4, ""));
        p->is_git_repo = (sqlite3_column_int(st_proj, 5) != 0);
        p->collapsed = (sqlite3_column_int(st_proj, 6) != 0);
        snprintf(p->custom_instructions, sizeof p->custom_instructions, "%s",
                 col_text_or(st_proj, 7, ""));
        snprintf(p->env_vars, sizeof p->env_vars, "%s", col_text_or(st_proj, 8, ""));
        snprintf(p->mcp_config_path, sizeof p->mcp_config_path, "%s",
                 col_text_or(st_proj, 9, ""));
        p->open_cursor_pos = INT64_MAX;
        p->open_cursor_exhausted = true;
        yyjson_doc *adoc = NULL;
        yyjson_val *aarr = parse_json_str_arr(col_text_or(st_proj, 10, "[]"), &adoc);
        if (aarr) load_actions_from_arr(p, aarr);
        if (adoc) yyjson_doc_free(adoc);
        load_android_signing_json(p, col_text_or(st_proj, 11, ""));
    }
    if (rc != SQLITE_DONE) {
        app_log_error("SQLite read projects failed: %s", sqlite3_errmsg(db));
        goto cleanup;
    }

    if (table_exists(db, "remote_collapsed")) {
        if (sqlite3_prepare_v2(db, "SELECT kind, id FROM remote_collapsed;",
                               -1, &st_rem_col, NULL) != SQLITE_OK) {
            app_log_error("SQLite prepare remote_collapsed failed: %s", sqlite3_errmsg(db));
            goto cleanup;
        }
        while ((rc = sqlite3_step(st_rem_col)) == SQLITE_ROW) {
            const char *kind = col_text_or(st_rem_col, 0, "");
            const char *rid = col_text_or(st_rem_col, 1, "");
            if (!rid[0]) continue;
            if (strcmp(kind, "worker") == 0) {
                (void)id_list_add(&tmp.collapsed_remote_workers,
                                  &tmp.collapsed_remote_worker_count,
                                  &tmp.collapsed_remote_worker_cap, rid);
            } else if (strcmp(kind, "project") == 0) {
                (void)id_list_add(&tmp.collapsed_remote_projects,
                                  &tmp.collapsed_remote_project_count,
                                  &tmp.collapsed_remote_project_cap, rid);
            }
        }
        if (rc != SQLITE_DONE) {
            app_log_error("SQLite read remote_collapsed failed: %s", sqlite3_errmsg(db));
            goto cleanup;
        }
    }

    if (table_exists(db, "prompt_snippets")) {
        if (sqlite3_prepare_v2(
                db,
                "SELECT id, project_id, name, body FROM prompt_snippets ORDER BY position ASC;",
                -1, &st_snip, NULL) != SQLITE_OK) {
            app_log_error("SQLite prepare prompt_snippets failed: %s", sqlite3_errmsg(db));
            goto cleanup;
        }
        while ((rc = sqlite3_step(st_snip)) == SQLITE_ROW) {
            const char *sid = col_text_or(st_snip, 0, "");
            const char *pid = col_text_or(st_snip, 1, "");
            const char *sname = col_text_or(st_snip, 2, "");
            const char *sbody = col_text_or(st_snip, 3, "");
            if (!sid[0] || !sname[0] || !sbody[0]) continue;
            (void)store_append_snippet(&tmp, sid, pid, sname, sbody);
        }
        if (rc != SQLITE_DONE) {
            app_log_error("SQLite read prompt_snippets failed: %s", sqlite3_errmsg(db));
            goto cleanup;
        }
    }

    if (sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(position), -1) + 1 FROM threads;",
                           -1, &st_max, NULL) != SQLITE_OK) {
        goto cleanup;
    }
    if (sqlite3_step(st_max) == SQLITE_ROW) {
        tmp.next_thread_pos = (int64_t)sqlite3_column_int64(st_max, 0);
    }

    if (!refresh_db_counts(&tmp, db)) goto cleanup;

    /* Load only page 1 of open thread headers per project */
    if (sqlite3_prepare_v2(
            db,
            THREAD_HEADER_SELECT_COLS
            " WHERE project_id = ?1 AND state != 2 AND" SIDEBAR_THREADS
            " ORDER BY position DESC, id DESC LIMIT ?2;",
            -1, &st_proj_thr, NULL) != SQLITE_OK) {
        goto cleanup;
    }
    for (int pi = 0; pi < tmp.project_count; ++pi) {
        mcode_project *p = &tmp.projects[pi];
        sqlite3_reset(st_proj_thr);
        sqlite3_clear_bindings(st_proj_thr);
        sqlite3_bind_text(st_proj_thr, 1, p->id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st_proj_thr, 2, MCODE_THREADS_PAGE_SIZE);
        int fetched = 0;
        int64_t oldest_pos = INT64_MAX;
        char oldest_id[MCODE_ID_MAX] = "";
        while ((rc = sqlite3_step(st_proj_thr)) == SQLITE_ROW) {
            ++fetched;
            mcode_thread row;
            unpack_thread_header_stmt(&tmp, st_proj_thr, &row);
            if (row.position < oldest_pos ||
                (row.position == oldest_pos && (!oldest_id[0] || strcmp(row.id, oldest_id) < 0))) {
                oldest_pos = row.position;
                snprintf(oldest_id, sizeof oldest_id, "%s", row.id);
            }
            if (!mcode_store_find_thread(&tmp, row.id)) {
                if (!insert_thread_sorted(&tmp, &row)) {
                    mcode_thread_free(&row);
                    goto cleanup;
                }
            } else {
                mcode_thread_free(&row);
            }
        }
        if (rc != SQLITE_DONE) goto cleanup;
        p->open_cursor_pos = oldest_pos;
        snprintf(p->open_cursor_id, sizeof p->open_cursor_id, "%s", oldest_id);
        p->open_cursor_exhausted = (fetched < MCODE_THREADS_PAGE_SIZE);
    }

    /* Load only page 1 of settled thread headers */
    if (sqlite3_prepare_v2(
            db,
            THREAD_HEADER_SELECT_COLS
            " WHERE state = 2 AND" SIDEBAR_THREADS " ORDER BY position DESC, id DESC LIMIT ?1;",
            -1, &st_settled, NULL) != SQLITE_OK) {
        goto cleanup;
    }
    sqlite3_bind_int(st_settled, 1, MCODE_THREADS_PAGE_SIZE);
    {
        int fetched = 0;
        int64_t oldest_pos = INT64_MAX;
        char oldest_id[MCODE_ID_MAX] = "";
        while ((rc = sqlite3_step(st_settled)) == SQLITE_ROW) {
            ++fetched;
            mcode_thread row;
            unpack_thread_header_stmt(&tmp, st_settled, &row);
            if (row.position < oldest_pos ||
                (row.position == oldest_pos && (!oldest_id[0] || strcmp(row.id, oldest_id) < 0))) {
                oldest_pos = row.position;
                snprintf(oldest_id, sizeof oldest_id, "%s", row.id);
            }
            if (!mcode_store_find_thread(&tmp, row.id)) {
                if (!insert_thread_sorted(&tmp, &row)) {
                    mcode_thread_free(&row);
                    goto cleanup;
                }
            } else {
                mcode_thread_free(&row);
            }
        }
        if (rc != SQLITE_DONE) goto cleanup;
        tmp.settled_cursor_pos = oldest_pos;
        snprintf(tmp.settled_cursor_id, sizeof tmp.settled_cursor_id, "%s", oldest_id);
        tmp.settled_cursor_exhausted = (fetched < MCODE_THREADS_PAGE_SIZE);
    }

    /* Load page 1 of orphan non-settled threads (defensive fallback) */
    if (sqlite3_prepare_v2(
            db,
            THREAD_HEADER_SELECT_COLS
            " WHERE state != 2 AND project_id NOT IN (SELECT id FROM projects) AND" SIDEBAR_THREADS
            " ORDER BY position DESC, id DESC LIMIT ?1;",
            -1, &st_orphan, NULL) != SQLITE_OK) {
        goto cleanup;
    }
    sqlite3_bind_int(st_orphan, 1, MCODE_THREADS_PAGE_SIZE);
    while ((rc = sqlite3_step(st_orphan)) == SQLITE_ROW) {
        mcode_thread row;
        unpack_thread_header_stmt(&tmp, st_orphan, &row);
        if (!mcode_store_find_thread(&tmp, row.id)) {
            if (!insert_thread_sorted(&tmp, &row)) {
                mcode_thread_free(&row);
                goto cleanup;
            }
        } else {
            mcode_thread_free(&row);
        }
    }
    if (rc != SQLITE_DONE) goto cleanup;

    /* Ensure the currently selected thread header is loaded even if outside page 1 */
    if (tmp.selected_thread_id[0] && !mcode_store_find_thread(&tmp, tmp.selected_thread_id)) {
        if (sqlite3_prepare_v2(db, THREAD_HEADER_SELECT_COLS " WHERE id = ?1;",
                               -1, &st_sel, NULL) != SQLITE_OK) {
            goto cleanup;
        }
        sqlite3_bind_text(st_sel, 1, tmp.selected_thread_id, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st_sel) == SQLITE_ROW) {
            mcode_thread row;
            unpack_thread_header_stmt(&tmp, st_sel, &row);
            if (!insert_thread_sorted(&tmp, &row)) {
                mcode_thread_free(&row);
                goto cleanup;
            }
        }
    }

    const mcode_thread *selected = mcode_store_find_thread(&tmp, tmp.selected_thread_id);
    if (selected && !mcode_store_load_comparison_runs(&tmp, selected->comparison_id)) goto cleanup;

    /* Hydrate turns eagerly ONLY for the selected thread so startup is O(1);
     * if opened read-only, hydrate all loaded threads before closing the DB handle. */
    if (readonly) {
        if (!load_visible_comparison_runs(&tmp)) goto cleanup;
        for (int i = 0; i < tmp.thread_count; ++i) {
            if (!hydrate_thread_turns_from_db(db, &tmp.threads[i])) goto cleanup;
            tmp.threads[i].last_turn_access_seq = ++tmp.turn_access_seq;
        }
    } else {
        mcode_thread *sel = mcode_store_find_thread(&tmp, tmp.selected_thread_id);
        if (sel) {
            if (!hydrate_thread_turns_from_db(db, sel)) goto cleanup;
            sel->last_turn_access_seq = ++tmp.turn_access_seq;
        }
    }

    if (!exec_sql(db, "COMMIT;")) goto cleanup;
    in_tx = false;
    ok = true;

cleanup:
    sqlite3_finalize(st_app);
    sqlite3_finalize(st_proj);
    sqlite3_finalize(st_rem_col);
    sqlite3_finalize(st_snip);
    sqlite3_finalize(st_max);
    sqlite3_finalize(st_proj_thr);
    sqlite3_finalize(st_settled);
    sqlite3_finalize(st_orphan);
    sqlite3_finalize(st_sel);
    if (in_tx) (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    if (ok) {
        mcode_store_free(store);
        *store = tmp;
        if (!readonly) {
            store->db = db;
            snprintf(store->db_path, sizeof store->db_path, "%s", path);
        } else {
            store->db = NULL;
            sqlite3_close(db);
        }
        store->revision++;
    } else {
        mcode_store_free(&tmp);
    }
    return ok;
}

bool mcode_store_load(mcode_store *store, const char *path) {
    if (!store || !path || !path[0]) return false;

    bool exists = false, is_dir = false;
    int64_t size = 0;
    path_stat_info(path, &exists, &is_dir, &size);
    if (is_dir) {
        app_log_error("Mcode state path is a directory: %s", path);
        return false;
    }
    if (!exists || size <= 0) return false;
    return load_store_from_db(store, path);
}

bool mcode_store_save(mcode_store *store, const char *path) {
    if (!store || !path || !path[0]) return false;

    sqlite3 *db = NULL;
    bool force_write_all = false;
    if (store->db && strcmp(store->db_path, path) == 0) {
        db = store->db;
    } else {
        force_write_all = true;
        if (store->db) {
            if (!load_visible_comparison_runs(store)) return false;
            /* Switching to a different DB file: hydrate any unloaded threads from the old DB
             * first so their turns are not lost in the new DB. */
            for (int i = 0; i < store->thread_count; ++i) {
                mcode_thread *t = &store->threads[i];
                if (t->in_db && !t->turns_loaded) {
                    if (!hydrate_thread_turns_from_db(store->db, t)) return false;
                }
            }
        }
        for (int i = 0; i < store->thread_count; ++i) {
            if (store->threads[i].turns_loaded) store->threads[i].turns_dirty = true;
        }
        bool readonly = false;
        db = open_store_db(path, true, &readonly);
        if (!db || readonly) {
            if (db) sqlite3_close(db);
            return false;
        }
        if (store->db) sqlite3_close(store->db);
        store->db = db;
        snprintf(store->db_path, sizeof store->db_path, "%s", path);
    }

    const char *saved_sel_proj = store->selected_project_id;
    const mcode_project *sel_p = mcode_store_find_project(store, saved_sel_proj);
    if (sel_p && mcode_project_is_remote(sel_p)) saved_sel_proj = "";

    const char *saved_sel_id = store->selected_thread_id;
    for (int i = 0; i < store->thread_count; ++i) {
        if (strcmp(store->threads[i].id, store->selected_thread_id) == 0) {
            if (mcode_thread_is_remote(&store->threads[i])) {
                saved_sel_id = "";
                break;
            }
            if (store->threads[i].is_draft) {
                saved_sel_id = "";
                for (int j = store->thread_count - 1; j >= 0; --j) {
                    if (!store->threads[j].is_draft &&
                        !mcode_thread_is_remote(&store->threads[j]) &&
                        strcmp(store->threads[j].project_id, store->threads[i].project_id) == 0) {
                        saved_sel_id = store->threads[j].id;
                        break;
                    }
                }
            }
            break;
        }
    }

    typedef struct {
        int64_t pos;
        bool saved;
        bool wrote_turns;
    } save_thread_plan;
    save_thread_plan *plan = NULL;
    if (store->thread_count > 0) {
        plan = calloc((size_t)store->thread_count, sizeof *plan);
        if (!plan) {
            app_log_error("Out of memory preparing Mcode save plan");
            return false;
        }
    }

    sqlite3_stmt *st_app = NULL;
    sqlite3_stmt *st_del_proj = NULL;
    sqlite3_stmt *st_proj = NULL;
    sqlite3_stmt *st_rem_col = NULL;
    sqlite3_stmt *st_snip = NULL;
    sqlite3_stmt *st_del_proj_thr = NULL;
    sqlite3_stmt *st_del_thr = NULL;
    sqlite3_stmt *st_max_pos = NULL;
    sqlite3_stmt *st_exists = NULL;
    sqlite3_stmt *st_thr = NULL;
    sqlite3_stmt *st_del_turns = NULL;
    sqlite3_stmt *st_ins_turn = NULL;
    int64_t db_max_pos = -1;
    bool in_tx = false;
    bool ok = false;

    if (!exec_sql(db, "BEGIN IMMEDIATE;")) goto cleanup;
    in_tx = true;

    if (sqlite3_prepare_v2(
            db,
            "INSERT INTO app_state ("
            "  id, selected_project_id, selected_thread_id, default_project_dir,"
            "  sidebar_ratio, diff_ratio, right_split_ratio, terminal_ratio,"
            "  show_sidebar, show_diff_panel, show_terminal_panel,"
            "  diff_inline_mode, settled_expanded, changes_expanded, files_expanded"
            ") VALUES (1, ?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14)"
            " ON CONFLICT(id) DO UPDATE SET"
            "  selected_project_id=excluded.selected_project_id,"
            "  selected_thread_id=excluded.selected_thread_id,"
            "  default_project_dir=excluded.default_project_dir,"
            "  sidebar_ratio=excluded.sidebar_ratio,"
            "  diff_ratio=excluded.diff_ratio,"
            "  right_split_ratio=excluded.right_split_ratio,"
            "  terminal_ratio=excluded.terminal_ratio,"
            "  show_sidebar=excluded.show_sidebar,"
            "  show_diff_panel=excluded.show_diff_panel,"
            "  show_terminal_panel=excluded.show_terminal_panel,"
            "  diff_inline_mode=excluded.diff_inline_mode,"
            "  settled_expanded=excluded.settled_expanded,"
            "  changes_expanded=excluded.changes_expanded,"
            "  files_expanded=excluded.files_expanded;",
            -1, &st_app, NULL) != SQLITE_OK) {
        app_log_error("SQLite prepare save app_state failed: %s", sqlite3_errmsg(db));
        goto cleanup;
    }
    sqlite3_bind_text(st_app, 1, saved_sel_proj, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st_app, 2, saved_sel_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st_app, 3, store->default_project_dir, -1, SQLITE_TRANSIENT);
    sqlite3_bind_double(st_app, 4, (double)store->sidebar_ratio);
    sqlite3_bind_double(st_app, 5, (double)store->diff_ratio);
    sqlite3_bind_double(st_app, 6, (double)store->right_split_ratio);
    sqlite3_bind_double(st_app, 7, (double)store->terminal_ratio);
    sqlite3_bind_int(st_app, 8, store->show_sidebar ? 1 : 0);
    sqlite3_bind_int(st_app, 9, store->show_diff_panel ? 1 : 0);
    sqlite3_bind_int(st_app, 10, store->show_terminal_panel ? 1 : 0);
    sqlite3_bind_int(st_app, 11, store->diff_inline_mode ? 1 : 0);
    sqlite3_bind_int(st_app, 12, store->settled_expanded ? 1 : 0);
    sqlite3_bind_int(st_app, 13, store->changes_expanded ? 1 : 0);
    sqlite3_bind_int(st_app, 14, store->files_expanded ? 1 : 0);
    if (sqlite3_step(st_app) != SQLITE_DONE) {
        app_log_error("SQLite save app_state failed: %s", sqlite3_errmsg(db));
        goto cleanup;
    }

    /* Apply explicit tombstones so concurrent instances and unloaded paginated
     * threads in SQLite stay intact. */
    if (sqlite3_prepare_v2(db, "DELETE FROM projects WHERE id = ?1;",
                           -1, &st_del_proj, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "DELETE FROM threads WHERE project_id = ?1;",
                           -1, &st_del_proj_thr, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "DELETE FROM threads WHERE id = ?1;",
                           -1, &st_del_thr, NULL) != SQLITE_OK) {
        app_log_error("SQLite prepare tombstones failed: %s", sqlite3_errmsg(db));
        goto cleanup;
    }
    for (int i = 0; i < store->deleted_project_count; ++i) {
        sqlite3_reset(st_del_proj);
        sqlite3_clear_bindings(st_del_proj);
        sqlite3_bind_text(st_del_proj, 1, store->deleted_project_ids[i], -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st_del_proj) != SQLITE_DONE) {
            app_log_error("SQLite delete project %s failed: %s",
                          store->deleted_project_ids[i], sqlite3_errmsg(db));
            goto cleanup;
        }

        sqlite3_reset(st_del_proj_thr);
        sqlite3_clear_bindings(st_del_proj_thr);
        sqlite3_bind_text(st_del_proj_thr, 1, store->deleted_project_ids[i], -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st_del_proj_thr) != SQLITE_DONE) {
            app_log_error("SQLite delete project threads %s failed: %s",
                          store->deleted_project_ids[i], sqlite3_errmsg(db));
            goto cleanup;
        }
    }
    for (int i = 0; i < store->deleted_thread_count; ++i) {
        sqlite3_reset(st_del_thr);
        sqlite3_clear_bindings(st_del_thr);
        sqlite3_bind_text(st_del_thr, 1, store->deleted_thread_ids[i], -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st_del_thr) != SQLITE_DONE) {
            app_log_error("SQLite delete thread %s failed: %s",
                          store->deleted_thread_ids[i], sqlite3_errmsg(db));
            goto cleanup;
        }
    }

    if (sqlite3_prepare_v2(
            db,
            "INSERT INTO projects ("
            "  id, position, name, path, default_branch, remote_url, is_git_repo,"
            "  collapsed, custom_instructions, env_vars, mcp_config_path, actions_json,"
            "  android_signing_json"
            ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13)"
            " ON CONFLICT(id) DO UPDATE SET"
            "  position=excluded.position,"
            "  name=excluded.name,"
            "  path=excluded.path,"
            "  default_branch=excluded.default_branch,"
            "  remote_url=excluded.remote_url,"
            "  is_git_repo=excluded.is_git_repo,"
            "  collapsed=excluded.collapsed,"
            "  custom_instructions=excluded.custom_instructions,"
            "  env_vars=excluded.env_vars,"
            "  mcp_config_path=excluded.mcp_config_path,"
            "  actions_json=excluded.actions_json,"
            "  android_signing_json=excluded.android_signing_json;",
            -1, &st_proj, NULL) != SQLITE_OK) {
        app_log_error("SQLite prepare save projects failed: %s", sqlite3_errmsg(db));
        goto cleanup;
    }
    int local_proj_pos = 0;
    for (int i = 0; i < store->project_count; ++i) {
        const mcode_project *p = &store->projects[i];
        if (mcode_project_is_remote(p)) continue;
        char *actions_json = serialize_actions_json_str(p);
        if (!actions_json) {
            app_log_error("Could not serialize quick actions for project %s", p->id);
            goto cleanup;
        }

        char *signing_json = serialize_android_signing_json_str(p);
        if (!signing_json) {
            free(actions_json);
            app_log_error("Could not serialize Android signing for project %s", p->id);
            goto cleanup;
        }

        sqlite3_reset(st_proj);
        sqlite3_clear_bindings(st_proj);
        sqlite3_bind_text(st_proj, 1, p->id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st_proj, 2, local_proj_pos++);
        sqlite3_bind_text(st_proj, 3, p->name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_proj, 4, p->path, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_proj, 5, p->default_branch, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_proj, 6, p->remote_url, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st_proj, 7, p->is_git_repo ? 1 : 0);
        sqlite3_bind_int(st_proj, 8, p->collapsed ? 1 : 0);
        sqlite3_bind_text(st_proj, 9, p->custom_instructions, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_proj, 10, p->env_vars, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_proj, 11, p->mcp_config_path, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_proj, 12, actions_json, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_proj, 13, signing_json, -1, SQLITE_TRANSIENT);
        free(actions_json);
        free(signing_json);

        if (sqlite3_step(st_proj) != SQLITE_DONE) {
            app_log_error("SQLite save project %s failed: %s", p->id, sqlite3_errmsg(db));
            goto cleanup;
        }
    }

    for (int i = 0; i < store->project_count; ++i) {
        const mcode_project *p = &store->projects[i];
        if (mcode_project_is_remote(p)) {
            (void)mcode_store_set_remote_project_collapsed(store, p->id, p->collapsed);
        }
    }
    if (!exec_sql(db, "DELETE FROM remote_collapsed;")) goto cleanup;
    if (store->collapsed_remote_worker_count > 0 || store->collapsed_remote_project_count > 0) {
        if (sqlite3_prepare_v2(
                db,
                "INSERT OR IGNORE INTO remote_collapsed (kind, id) VALUES (?1, ?2);",
                -1, &st_rem_col, NULL) != SQLITE_OK) {
            app_log_error("SQLite prepare save remote_collapsed failed: %s", sqlite3_errmsg(db));
            goto cleanup;
        }
        for (int i = 0; i < store->collapsed_remote_worker_count; ++i) {
            sqlite3_reset(st_rem_col);
            sqlite3_clear_bindings(st_rem_col);
            sqlite3_bind_text(st_rem_col, 1, "worker", -1, SQLITE_STATIC);
            sqlite3_bind_text(st_rem_col, 2, store->collapsed_remote_workers[i], -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st_rem_col) != SQLITE_DONE) {
                app_log_error("SQLite save remote worker collapse failed: %s", sqlite3_errmsg(db));
                goto cleanup;
            }
        }
        for (int i = 0; i < store->collapsed_remote_project_count; ++i) {
            sqlite3_reset(st_rem_col);
            sqlite3_clear_bindings(st_rem_col);
            sqlite3_bind_text(st_rem_col, 1, "project", -1, SQLITE_STATIC);
            sqlite3_bind_text(st_rem_col, 2, store->collapsed_remote_projects[i], -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st_rem_col) != SQLITE_DONE) {
                app_log_error("SQLite save remote project collapse failed: %s", sqlite3_errmsg(db));
                goto cleanup;
            }
        }
    }

    if (!exec_sql(db, "DELETE FROM prompt_snippets;")) goto cleanup;
    if (store->snippet_count > 0) {
        if (sqlite3_prepare_v2(
                db,
                "INSERT INTO prompt_snippets (id, project_id, name, body, position)"
                " VALUES (?1, ?2, ?3, ?4, ?5);",
                -1, &st_snip, NULL) != SQLITE_OK) {
            app_log_error("SQLite prepare save prompt_snippets failed: %s", sqlite3_errmsg(db));
            goto cleanup;
        }
        for (int i = 0; i < store->snippet_count; ++i) {
            const mcode_prompt_snippet *sn = &store->snippets[i];
            sqlite3_reset(st_snip);
            sqlite3_clear_bindings(st_snip);
            sqlite3_bind_text(st_snip, 1, sn->id, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st_snip, 2, sn->project_id, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st_snip, 3, sn->name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st_snip, 4, sn->body, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st_snip, 5, i);
            if (sqlite3_step(st_snip) != SQLITE_DONE) {
                app_log_error("SQLite save prompt_snippet %s failed: %s", sn->id, sqlite3_errmsg(db));
                goto cleanup;
            }
        }
    }

    if (sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(position), -1) FROM threads;",
                           -1, &st_max_pos, NULL) != SQLITE_OK) {
        app_log_error("SQLite prepare max thread position failed: %s", sqlite3_errmsg(db));
        goto cleanup;
    }
    if (sqlite3_step(st_max_pos) == SQLITE_ROW) {
        db_max_pos = (int64_t)sqlite3_column_int64(st_max_pos, 0);
    }

    if (sqlite3_prepare_v2(db, "SELECT 1 FROM threads WHERE id = ?1;",
                           -1, &st_exists, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(
            db,
            "INSERT INTO threads ("
            "  id, position, project_id, title, agent, model, reasoning_effort,"
            "  speed_mode, permission_mode, auto_approve, workdir, branch,"
            "  is_worktree, worktree_base, session_id, state, created_at,"
            "  updated_at, scroll_y, scroll_at_bottom, queued_messages_json,"
            "  turn_count, last_turn_failed, session_fork_pending,"
            "  fork_last_turn_id, revert_before_turn_id, comparison_id"
            ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12,"
            "          ?13, ?14, ?15, ?16, ?17, ?18, ?19, ?20, ?21, ?22, ?23,"
            "          ?24, ?25, ?26, ?27)"
            " ON CONFLICT(id) DO UPDATE SET"
            "  position=excluded.position,"
            "  project_id=excluded.project_id,"
            "  title=excluded.title,"
            "  agent=excluded.agent,"
            "  model=excluded.model,"
            "  reasoning_effort=excluded.reasoning_effort,"
            "  speed_mode=excluded.speed_mode,"
            "  permission_mode=excluded.permission_mode,"
            "  auto_approve=excluded.auto_approve,"
            "  workdir=excluded.workdir,"
            "  branch=excluded.branch,"
            "  is_worktree=excluded.is_worktree,"
            "  worktree_base=excluded.worktree_base,"
            "  session_id=excluded.session_id,"
            "  state=excluded.state,"
            "  created_at=excluded.created_at,"
            "  updated_at=excluded.updated_at,"
            "  scroll_y=excluded.scroll_y,"
            "  scroll_at_bottom=excluded.scroll_at_bottom,"
            "  queued_messages_json=excluded.queued_messages_json,"
            "  turn_count=CASE WHEN ?28 THEN excluded.turn_count ELSE threads.turn_count END,"
            "  last_turn_failed=CASE WHEN ?28 THEN excluded.last_turn_failed ELSE threads.last_turn_failed END,"
            "  session_fork_pending=excluded.session_fork_pending,"
            "  fork_last_turn_id=excluded.fork_last_turn_id,"
            "  revert_before_turn_id=excluded.revert_before_turn_id,"
            "  comparison_id=excluded.comparison_id;",
            -1, &st_thr, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "DELETE FROM turns WHERE thread_id = ?1;",
                           -1, &st_del_turns, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(
            db,
            "INSERT INTO turns ("
            "  thread_id, turn_index, prompt, prompt_images_json, created_at,"
            "  duration_sec, failed, steered, input_tokens, output_tokens,"
            "  cached_tokens, context_tokens, context_window, cost_usd,"
            "  checkpoint_tree, plan_title, plan_steps_json, blocks_json,"
            "  provider_turn_id"
            ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12,"
            "          ?13, ?14, ?15, ?16, ?17, ?18, ?19);",
            -1, &st_ins_turn, NULL) != SQLITE_OK) {
        app_log_error("SQLite prepare save threads/turns failed: %s", sqlite3_errmsg(db));
        goto cleanup;
    }

    for (int i = 0; i < store->thread_count; ++i) {
        mcode_thread *t = &store->threads[i];
        if (t->is_draft || mcode_thread_is_remote(t)) continue;
        if (id_list_contains(store->deleted_project_ids, store->deleted_project_count,
                             t->project_id)) {
            continue;
        }

        sqlite3_reset(st_exists);
        sqlite3_clear_bindings(st_exists);
        sqlite3_bind_text(st_exists, 1, t->id, -1, SQLITE_TRANSIENT);
        int ex_rc = sqlite3_step(st_exists);
        if (ex_rc != SQLITE_ROW && ex_rc != SQLITE_DONE) {
            app_log_error("SQLite check thread %s failed: %s", t->id, sqlite3_errmsg(db));
            goto cleanup;
        }
        bool existed = (ex_rc == SQLITE_ROW);

        bool write_turns = t->turns_loaded &&
                           (t->turns_dirty || (!existed && t->turn_count > 0) || force_write_all);
        uint64_t cur_hash = thread_header_hash(store, t);
        bool header_changed = force_write_all || !t->in_db || (cur_hash != t->saved_header_hash);

        /* Never resurrect a thread deleted by another instance without loaded dirty turns,
         * and never overwrite untouched threads that another instance may have updated. */
        if (!force_write_all && t->in_db) {
            if (!existed && !write_turns) continue;
            if (existed && !header_changed && !write_turns) continue;
        }

        int64_t save_pos = t->position;
        if (!t->in_db && !existed && save_pos <= db_max_pos) {
            save_pos = ++db_max_pos;
        } else if (save_pos > db_max_pos) {
            db_max_pos = save_pos;
        }

        char *queued_json = serialize_queued_msgs_json_str(t);
        if (!queued_json) {
            app_log_error("Could not serialize queued messages for thread %s", t->id);
            goto cleanup;
        }

        int save_turn_count = mcode_thread_turn_count(t);
        int save_last_failed = mcode_thread_last_failed(t) ? 1 : 0;

        sqlite3_reset(st_thr);
        sqlite3_clear_bindings(st_thr);
        sqlite3_bind_text(st_thr, 1, t->id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st_thr, 2, (sqlite3_int64)save_pos);
        sqlite3_bind_text(st_thr, 3, t->project_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_thr, 4, t->title, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st_thr, 5, (int)t->agent);
        sqlite3_bind_text(st_thr, 6, t->model, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_thr, 7, t->reasoning_effort, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_thr, 8, speed_mode_to_str(t->speed_mode), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_thr, 9, permission_mode_to_str(t->perm_mode), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st_thr, 10, t->perm_mode == MCODE_PERM_FULL_ACCESS ? 1 : 0);
        sqlite3_bind_text(st_thr, 11, t->workdir, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_thr, 12, t->branch, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st_thr, 13, t->is_worktree ? 1 : 0);
        sqlite3_bind_text(st_thr, 14, t->is_worktree ? t->worktree_base : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_thr, 15, t->session_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st_thr, 16, (int)t->state);
        sqlite3_bind_int64(st_thr, 17, (sqlite3_int64)t->created_at);
        sqlite3_bind_int64(st_thr, 18, (sqlite3_int64)t->updated_at);
        if (t->has_scroll_y && isfinite(t->scroll_y) && t->scroll_y >= 0.0f) {
            sqlite3_bind_double(st_thr, 19, (double)t->scroll_y);
            sqlite3_bind_int(st_thr, 20, t->scroll_at_bottom ? 1 : 0);
        } else {
            sqlite3_bind_null(st_thr, 19);
            sqlite3_bind_int(st_thr, 20, 0);
        }
        sqlite3_bind_text(st_thr, 21, queued_json, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st_thr, 22, save_turn_count);
        sqlite3_bind_int(st_thr, 23, save_last_failed);
        sqlite3_bind_int(st_thr, 24, t->session_fork_pending ? 1 : 0);
        sqlite3_bind_text(st_thr, 25, t->fork_last_turn_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_thr, 26, t->revert_before_turn_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st_thr, 27, t->comparison_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st_thr, 28, write_turns ? 1 : 0);
        free(queued_json);

        if (sqlite3_step(st_thr) != SQLITE_DONE) {
            app_log_error("SQLite save thread %s failed: %s", t->id, sqlite3_errmsg(db));
            goto cleanup;
        }

        if (write_turns) {
            sqlite3_reset(st_del_turns);
            sqlite3_clear_bindings(st_del_turns);
            sqlite3_bind_text(st_del_turns, 1, t->id, -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st_del_turns) != SQLITE_DONE) {
                app_log_error("SQLite clear turns for thread %s failed: %s",
                              t->id, sqlite3_errmsg(db));
                goto cleanup;
            }

            for (int ti = 0; ti < t->turn_count; ++ti) {
                const mcode_turn *tr = &t->turns[ti];
                char *pimgs_json = serialize_image_list_json_str(&tr->prompt_images);
                char *psteps_json = serialize_plan_steps_json_str(tr);
                char *blocks_json = serialize_blocks_json_str(tr);
                if (!pimgs_json || !psteps_json || !blocks_json) {
                    app_log_error("Could not serialize turn %d for thread %s", ti, t->id);
                    free(pimgs_json);
                    free(psteps_json);
                    free(blocks_json);
                    goto cleanup;
                }

                sqlite3_reset(st_ins_turn);
                sqlite3_clear_bindings(st_ins_turn);
                sqlite3_bind_text(st_ins_turn, 1, t->id, -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(st_ins_turn, 2, ti);
                sqlite3_bind_text(st_ins_turn, 3, mcode_str_cstr(&tr->prompt), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st_ins_turn, 4, pimgs_json, -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(st_ins_turn, 5, (sqlite3_int64)tr->created_at);
                sqlite3_bind_double(st_ins_turn, 6,
                                    isfinite(tr->duration_sec) ? (double)tr->duration_sec : 0.0);
                sqlite3_bind_int(st_ins_turn, 7, tr->failed ? 1 : 0);
                sqlite3_bind_int(st_ins_turn, 8, tr->steered ? 1 : 0);
                sqlite3_bind_int64(st_ins_turn, 9, (sqlite3_int64)tr->input_tokens);
                sqlite3_bind_int64(st_ins_turn, 10, (sqlite3_int64)tr->output_tokens);
                sqlite3_bind_int64(st_ins_turn, 11, (sqlite3_int64)tr->cached_tokens);
                sqlite3_bind_int64(st_ins_turn, 12, (sqlite3_int64)tr->context_tokens);
                sqlite3_bind_int64(st_ins_turn, 13, (sqlite3_int64)tr->context_window);
                sqlite3_bind_double(st_ins_turn, 14, isfinite(tr->cost_usd) ? tr->cost_usd : 0.0);
                sqlite3_bind_text(st_ins_turn, 15, tr->checkpoint_tree, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st_ins_turn, 16, tr->plan_title, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st_ins_turn, 17, psteps_json, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st_ins_turn, 18, blocks_json, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st_ins_turn, 19, tr->provider_turn_id, -1, SQLITE_TRANSIENT);
                free(pimgs_json);
                free(psteps_json);
                free(blocks_json);

                if (sqlite3_step(st_ins_turn) != SQLITE_DONE) {
                    app_log_error("SQLite save turn %d for thread %s failed: %s",
                                  ti, t->id, sqlite3_errmsg(db));
                    goto cleanup;
                }
            }
        }

        if (!sync_thread_fts(db, store, t, write_turns, existed)) goto cleanup;
        plan[i].pos = save_pos;
        plan[i].saved = true;
        plan[i].wrote_turns = write_turns;
    }

    if (!exec_sql(db, "COMMIT;")) goto cleanup;
    in_tx = false;

    for (int i = 0; i < store->thread_count; ++i) {
        if (!plan || !plan[i].saved) continue;
        mcode_thread *t = &store->threads[i];
        t->position = plan[i].pos;
        t->in_db = true;
        t->db_state = t->state;
        if (plan[i].wrote_turns && t->turns_loaded) {
            t->stored_turn_count = t->turn_count;
            t->last_turn_failed = (t->turn_count > 0 && t->turns[t->turn_count - 1].failed);
            t->turns_dirty = false;
        }
        t->saved_header_hash = thread_header_hash(store, t);
    }
    if (db_max_pos + 1 > store->next_thread_pos) {
        store->next_thread_pos = db_max_pos + 1;
    }
    store->deleted_thread_count = 0;
    store->deleted_project_count = 0;
    (void)refresh_db_counts(store, db);
    store->revision++;
    ok = true;

cleanup:
    free(plan);
    sqlite3_finalize(st_app);
    sqlite3_finalize(st_del_proj);
    sqlite3_finalize(st_proj);
    sqlite3_finalize(st_rem_col);
    sqlite3_finalize(st_snip);
    sqlite3_finalize(st_del_proj_thr);
    sqlite3_finalize(st_del_thr);
    sqlite3_finalize(st_max_pos);
    sqlite3_finalize(st_exists);
    sqlite3_finalize(st_thr);
    sqlite3_finalize(st_del_turns);
    sqlite3_finalize(st_ins_turn);
    if (in_tx) (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    if (!ok) app_log_error("Could not save Mcode state to %s", path);
    return ok;
}

mcode_thread *mcode_store_fork_thread(mcode_store *store, const mcode_thread *src,
                                      int max_turns, const char *title_override) {
    if (!store || !src) return NULL;
    mcode_thread *mut_src = mcode_store_find_thread(store, src->id);
    if (mut_src) (void)mcode_store_ensure_turns_loaded(store, mut_src);
    const mcode_thread *src_cur = mut_src ? mut_src : src;

    /* Snapshot metadata before mcode_store_add_thread may realloc store->threads. */
    mcode_thread meta = *src_cur;
    int copy_turns = src_cur->turn_count;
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
    dst->session_id[0] = '\0';
    dst->session_fork_pending = false;
    dst->fork_last_turn_id[0] = '\0';
    dst->revert_before_turn_id[0] = '\0';

    const mcode_thread *re_src = mcode_store_find_thread(store, meta.id);
    int src_total_turns = re_src ? re_src->turn_count : meta.turn_count;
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
            snprintf(dt->provider_turn_id, sizeof dt->provider_turn_id, "%s", st->provider_turn_id);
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

    /* Use native provider session fork where supported (Claude full-fork via --fork-session,
     * Codex full or per-turn fork via thread/fork). Other cases clear session_id and replay
     * bounded prior transcript context on the first turn. */
    if (meta.session_id[0] && dst->turn_count > 0) {
        bool full_fork = (dst->turn_count == src_total_turns);
        if (meta.agent == APP_AGENT_CLAUDE && full_fork && !meta.revert_before_turn_id[0]) {
            snprintf(dst->session_id, sizeof dst->session_id, "%s", meta.session_id);
            dst->session_fork_pending = true;
        } else if (meta.agent == APP_AGENT_CODEX) {
            if (full_fork && !meta.revert_before_turn_id[0]) {
                snprintf(dst->session_id, sizeof dst->session_id, "%s", meta.session_id);
                dst->session_fork_pending = true;
                snprintf(dst->fork_last_turn_id, sizeof dst->fork_last_turn_id,
                         "%s", meta.fork_last_turn_id);
            } else if (dst->turns[dst->turn_count - 1].provider_turn_id[0]) {
                snprintf(dst->session_id, sizeof dst->session_id, "%s", meta.session_id);
                dst->session_fork_pending = true;
                snprintf(dst->fork_last_turn_id, sizeof dst->fork_last_turn_id,
                         "%s", dst->turns[dst->turn_count - 1].provider_turn_id);
            }
        }
    }

    dst->turns_loaded = true;
    dst->turns_dirty = true;
    dst->stored_turn_count = dst->turn_count;
    dst->last_turn_failed = (dst->turn_count > 0 && dst->turns[dst->turn_count - 1].failed);
    store->revision++;
    return dst;
}

bool mcode_store_truncate_turns(mcode_thread *thread, int keep_turns) {
    if (!thread || keep_turns < 0 || keep_turns > thread->turn_count) return false;
    if (keep_turns == thread->turn_count) return true;
    char dropped_turn_id[128] = "";
    if (keep_turns < thread->turn_count && thread->turns[keep_turns].provider_turn_id[0]) {
        snprintf(dropped_turn_id, sizeof dropped_turn_id, "%s",
                 thread->turns[keep_turns].provider_turn_id);
    }
    for (int i = keep_turns; i < thread->turn_count; ++i) mcode_turn_free(&thread->turns[i]);
    thread->turn_count = keep_turns;

    /* Preserve Codex session via native thread/revert (or narrowed pending thread/fork)
     * when the dropped turn boundary has a recorded provider turn ID. */
    if (thread->agent == APP_AGENT_CODEX && thread->session_id[0] && keep_turns > 0) {
        if (thread->session_fork_pending) {
            if (thread->turns[keep_turns - 1].provider_turn_id[0]) {
                snprintf(thread->fork_last_turn_id, sizeof thread->fork_last_turn_id,
                         "%s", thread->turns[keep_turns - 1].provider_turn_id);
                thread->revert_before_turn_id[0] = '\0';
            } else {
                thread->session_id[0] = '\0';
                thread->session_fork_pending = false;
                thread->fork_last_turn_id[0] = '\0';
                thread->revert_before_turn_id[0] = '\0';
            }
        } else if (dropped_turn_id[0]) {
            snprintf(thread->revert_before_turn_id, sizeof thread->revert_before_turn_id,
                     "%s", dropped_turn_id);
        } else {
            thread->session_id[0] = '\0';
            thread->session_fork_pending = false;
            thread->fork_last_turn_id[0] = '\0';
            thread->revert_before_turn_id[0] = '\0';
        }
    } else {
        thread->session_id[0] = '\0'; /* Reset CLI session since transcript diverged */
        thread->session_fork_pending = false;
        thread->fork_last_turn_id[0] = '\0';
        thread->revert_before_turn_id[0] = '\0';
    }
    thread->turns_loaded = true;
    thread->turns_dirty = true;
    thread->stored_turn_count = keep_turns;
    thread->last_turn_failed = (keep_turns > 0 && thread->turns[keep_turns - 1].failed);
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
