#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_remote_proto.h"
#include "mcode_proc.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincred.h>
#else
#include <unistd.h>
#endif

const char *mcode_remote_os_tag(void) {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

void mcode_remote_hostname(char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
#ifdef _WIN32
    DWORD len = (DWORD)(cap - 1);
    if (!GetComputerNameA(out, &len) || !out[0]) {
        snprintf(out, cap, "windows-pc");
    }
#else
    if (gethostname(out, cap - 1) != 0 || !out[0]) {
        snprintf(out, cap, "mcode-host");
    } else {
        out[cap - 1] = '\0';
        char *dot = strchr(out, '.');
        if (dot && dot > out) *dot = '\0';
    }
#endif
}

void mcode_remote_make_local_id(const char *worker_id, const char *remote_id,
                                char *out, size_t cap) {
    if (!out || cap == 0) return;
    snprintf(out, cap, "rem:%s:%s",
             worker_id ? worker_id : "",
             remote_id ? remote_id : "");
}

static const char *jstr(yyjson_val *obj, const char *key, const char *fallback) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    return yyjson_is_str(v) ? yyjson_get_str(v) : fallback;
}

static int64_t ji64(yyjson_val *obj, const char *key, int64_t fallback) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (yyjson_is_sint(v)) return yyjson_get_sint(v);
    if (yyjson_is_uint(v)) return (int64_t)yyjson_get_uint(v);
    return fallback;
}

static double jnum(yyjson_val *obj, const char *key, double fallback) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    return yyjson_is_num(v) ? yyjson_get_num(v) : fallback;
}

static bool jbool(yyjson_val *obj, const char *key, bool fallback) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    return yyjson_is_bool(v) ? yyjson_get_bool(v) : fallback;
}

static bool rjson_arr_add_utf8(yyjson_mut_doc *doc, yyjson_mut_val *arr, const char *s) {
    if (!s) s = "";
    size_t len = strlen(s);
    if (mcode_utf8_is_valid(s, len)) {
        return yyjson_mut_arr_add_strncpy(doc, arr, s, len);
    }
    mcode_str clean;
    mcode_str_init(&clean);
    if (!mcode_utf8_sanitize(&clean, s, len)) {
        mcode_str_free(&clean);
        return false;
    }
    bool ok = yyjson_mut_arr_add_strncpy(doc, arr, mcode_str_cstr(&clean), clean.len);
    mcode_str_free(&clean);
    return ok;
}

static bool rjson_add_utf8(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                           const char *key, const char *s) {
    if (!s) s = "";
    size_t len = strlen(s);
    if (mcode_utf8_is_valid(s, len)) {
        return yyjson_mut_obj_add_strncpy(doc, obj, key, s, len);
    }
    mcode_str clean;
    mcode_str_init(&clean);
    if (!mcode_utf8_sanitize(&clean, s, len)) {
        mcode_str_free(&clean);
        return false;
    }
    bool ok = yyjson_mut_obj_add_strncpy(doc, obj, key, mcode_str_cstr(&clean), clean.len);
    mcode_str_free(&clean);
    return ok;
}

static bool rjson_add_finite_real(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                                  const char *key, double val) {
    return yyjson_mut_obj_add_real(doc, obj, key, isfinite(val) ? val : 0.0);
}

void mcode_remote_json_project_config(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                                      const mcode_project *p) {
    if (!doc || !obj || !p) return;
    yyjson_mut_val *acts = yyjson_mut_arr(doc);
    int n = p->action_count;
    if (n < 0) n = 0;
    if (n > MCODE_MAX_QUICK_ACTIONS) n = MCODE_MAX_QUICK_ACTIONS;
    for (int i = 0; i < n; ++i) {
        yyjson_mut_val *ao = yyjson_mut_obj(doc);
        rjson_add_utf8(doc, ao, "name", p->actions[i].name);
        rjson_add_utf8(doc, ao, "command", p->actions[i].command);
        yyjson_mut_arr_append(acts, ao);
    }
    yyjson_mut_obj_add_val(doc, obj, "actions", acts);
    rjson_add_utf8(doc, obj, "custom_instructions", p->custom_instructions);
    rjson_add_utf8(doc, obj, "env_vars", p->env_vars);
    rjson_add_utf8(doc, obj, "mcp_config_path", p->mcp_config_path);
}

yyjson_mut_val *mcode_remote_json_project(yyjson_mut_doc *doc, const mcode_project *p) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    if (!o || !p) return o;
    rjson_add_utf8(doc, o, "id", p->id);
    rjson_add_utf8(doc, o, "name", p->name);
    rjson_add_utf8(doc, o, "path", p->path);
    rjson_add_utf8(doc, o, "default_branch", p->default_branch);
    rjson_add_utf8(doc, o, "remote_url", p->remote_url);
    yyjson_mut_obj_add_bool(doc, o, "is_git_repo", p->is_git_repo);
    mcode_remote_json_project_config(doc, o, p);
    return o;
}

yyjson_mut_val *mcode_remote_json_thread_header(yyjson_mut_doc *doc, const mcode_thread *t) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    if (!o || !t) return o;
    bool running = mcode_thread_is_running(t);
    bool needs_approval = running && t->pending_approval.active;
    bool needs_question = t->pending_question.active && t->pending_question.count > 0 &&
                          (running || t->pending_question.is_async);

    rjson_add_utf8(doc, o, "id", t->id);
    rjson_add_utf8(doc, o, "project_id", t->project_id);
    rjson_add_utf8(doc, o, "title", t->title);
    yyjson_mut_obj_add_int(doc, o, "agent", (int)t->agent);
    rjson_add_utf8(doc, o, "model", t->model);
    rjson_add_utf8(doc, o, "reasoning_effort", t->reasoning_effort);
    yyjson_mut_obj_add_int(doc, o, "speed_mode", (int)t->speed_mode);
    yyjson_mut_obj_add_int(doc, o, "perm_mode", (int)t->perm_mode);
    yyjson_mut_obj_add_bool(doc, o, "auto_approve", t->auto_approve);
    rjson_add_utf8(doc, o, "workdir", t->workdir);
    rjson_add_utf8(doc, o, "branch", t->branch);
    yyjson_mut_obj_add_int(doc, o, "state", (int)t->state);
    yyjson_mut_obj_add_sint(doc, o, "created_at", t->created_at);
    yyjson_mut_obj_add_sint(doc, o, "updated_at", t->updated_at);
    yyjson_mut_obj_add_int(doc, o, "turn_count", mcode_thread_turn_count(t));
    yyjson_mut_obj_add_bool(doc, o, "last_turn_failed", mcode_thread_last_failed(t));
    yyjson_mut_obj_add_bool(doc, o, "running", running);
    yyjson_mut_obj_add_bool(doc, o, "needs_approval", needs_approval);
    yyjson_mut_obj_add_bool(doc, o, "needs_question", needs_question);
    yyjson_mut_obj_add_int(doc, o, "queued_count", t->queued_count);
    yyjson_mut_obj_add_bool(doc, o, "queue_paused", t->queue_paused);
    yyjson_mut_obj_add_bool(doc, o, "steer_pending", t->steer_pending);
    rjson_add_utf8(doc, o, "status_text", t->status_text);
    return o;
}

yyjson_mut_val *mcode_remote_json_thread_full(yyjson_mut_doc *doc, const mcode_thread *t) {
    yyjson_mut_val *o = mcode_remote_json_thread_header(doc, t);
    if (!o || !t) return o;

    yyjson_mut_val *turns_arr = yyjson_mut_arr(doc);
    yyjson_mut_obj_add_val(doc, o, "turns", turns_arr);

    double now = mcode_now_mono();
    for (int ti = 0; ti < t->turn_count; ++ti) {
        const mcode_turn *tr = &t->turns[ti];
        yyjson_mut_val *to = yyjson_mut_obj(doc);
        rjson_add_utf8(doc, to, "prompt", mcode_str_cstr(&tr->prompt));
        yyjson_mut_obj_add_sint(doc, to, "created_at", tr->created_at);
        float dur = tr->duration_sec;
        if (tr->running && tr->started_mono > 0.0) {
            float live = (float)(now - tr->started_mono);
            if (live > dur) dur = live;
        }
        rjson_add_finite_real(doc, to, "duration_sec", (double)dur);
        yyjson_mut_obj_add_bool(doc, to, "running", tr->running);
        yyjson_mut_obj_add_bool(doc, to, "failed", tr->failed);
        yyjson_mut_obj_add_bool(doc, to, "steered", tr->steered);
        yyjson_mut_obj_add_sint(doc, to, "input_tokens", tr->input_tokens);
        yyjson_mut_obj_add_sint(doc, to, "output_tokens", tr->output_tokens);
        yyjson_mut_obj_add_sint(doc, to, "cached_tokens", tr->cached_tokens);
        yyjson_mut_obj_add_sint(doc, to, "context_tokens", tr->context_tokens);
        yyjson_mut_obj_add_sint(doc, to, "context_window", tr->context_window);
        rjson_add_finite_real(doc, to, "cost_usd", tr->cost_usd);
        rjson_add_utf8(doc, to, "plan_title", tr->plan_title);
        if (tr->prompt_images.count > 0) {
            yyjson_mut_val *pimgs = yyjson_mut_arr(doc);
            for (int pi = 0; pi < tr->prompt_images.count; ++pi) {
                if (tr->prompt_images.items[pi][0]) {
                    rjson_arr_add_utf8(doc, pimgs, tr->prompt_images.items[pi]);
                }
            }
            yyjson_mut_obj_add_val(doc, to, "prompt_images", pimgs);
        }

        yyjson_mut_val *plans = yyjson_mut_arr(doc);
        yyjson_mut_obj_add_val(doc, to, "plan_steps", plans);
        for (int pi = 0; pi < tr->plan_step_count; ++pi) {
            yyjson_mut_val *po = yyjson_mut_obj(doc);
            rjson_add_utf8(doc, po, "title", tr->plan_steps[pi].title);
            rjson_add_utf8(doc, po, "detail", tr->plan_steps[pi].detail);
            yyjson_mut_obj_add_int(doc, po, "status", (int)tr->plan_steps[pi].status);
            yyjson_mut_arr_append(plans, po);
        }

        yyjson_mut_val *blocks = yyjson_mut_arr(doc);
        yyjson_mut_obj_add_val(doc, to, "blocks", blocks);
        for (int bi = 0; bi < tr->block_count; ++bi) {
            const mcode_block *b = &tr->blocks[bi];
            yyjson_mut_val *bo = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_int(doc, bo, "kind", (int)b->kind);
            rjson_add_utf8(doc, bo, "text", mcode_str_cstr(&b->text));
            if (b->kind == MCODE_BLOCK_REASONING) {
                yyjson_mut_obj_add_bool(doc, bo, "thinking", b->thinking);
            } else if (b->kind == MCODE_BLOCK_TOOL) {
                rjson_add_utf8(doc, bo, "tool_id", b->tool_id);
                rjson_add_utf8(doc, bo, "tool_name", b->tool_name);
                rjson_add_utf8(doc, bo, "tool_detail", b->tool_detail);
                rjson_add_utf8(doc, bo, "input", mcode_str_cstr(&b->input));
                rjson_add_utf8(doc, bo, "output", mcode_str_cstr(&b->output));
                yyjson_mut_obj_add_int(doc, bo, "status", (int)b->status);
            } else if (b->kind == MCODE_BLOCK_IMAGE) {
                rjson_add_utf8(doc, bo, "image_path", b->image_path);
            } else if (b->kind == MCODE_BLOCK_STEER && b->images.count > 0) {
                yyjson_mut_val *simgs = yyjson_mut_arr(doc);
                for (int si = 0; si < b->images.count; ++si) {
                    if (b->images.items[si][0]) {
                        rjson_arr_add_utf8(doc, simgs, b->images.items[si]);
                    }
                }
                yyjson_mut_obj_add_val(doc, bo, "images", simgs);
            } else if (b->kind == MCODE_BLOCK_NOTICE) {
                yyjson_mut_obj_add_int(doc, bo, "notice_tone", (int)b->notice_tone);
            }
            rjson_add_finite_real(doc, bo, "duration_sec", (double)b->duration_sec);
            yyjson_mut_arr_append(blocks, bo);
        }
        yyjson_mut_arr_append(turns_arr, to);
    }

    if (t->pending_approval.active) {
        const mcode_pending_approval *pa = &t->pending_approval;
        yyjson_mut_val *ao = yyjson_mut_obj(doc);
        rjson_add_utf8(doc, ao, "title", pa->title);
        rjson_add_utf8(doc, ao, "tool_name", pa->tool_name);
        rjson_add_utf8(doc, ao, "command", pa->command);
        rjson_add_utf8(doc, ao, "reason", pa->reason);
        rjson_add_utf8(doc, ao, "details", pa->details);
        yyjson_mut_obj_add_bool(doc, ao, "can_allow_session", pa->can_allow_session);
        yyjson_mut_obj_add_val(doc, o, "pending_approval", ao);
    }

    if (t->pending_question.active && t->pending_question.count > 0) {
        const mcode_pending_question *pq = &t->pending_question;
        yyjson_mut_val *qo = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_bool(doc, qo, "is_async", pq->is_async);
        yyjson_mut_val *items = yyjson_mut_arr(doc);
        yyjson_mut_obj_add_val(doc, qo, "items", items);
        for (int i = 0; i < pq->count && i < MCODE_MAX_QUESTIONS; ++i) {
            const mcode_question_item *it = &pq->items[i];
            yyjson_mut_val *io = yyjson_mut_obj(doc);
            rjson_add_utf8(doc, io, "id", it->id);
            rjson_add_utf8(doc, io, "other_id", it->other_id);
            rjson_add_utf8(doc, io, "header", it->header);
            rjson_add_utf8(doc, io, "question", it->question);
            yyjson_mut_obj_add_bool(doc, io, "multi_select", it->multi_select);
            yyjson_mut_obj_add_bool(doc, io, "allow_other", it->allow_other);
            yyjson_mut_obj_add_bool(doc, io, "is_secret", it->is_secret);
            yyjson_mut_obj_add_int(doc, io, "value_kind", (int)it->value_kind);
            yyjson_mut_val *opts = yyjson_mut_arr(doc);
            yyjson_mut_obj_add_val(doc, io, "options", opts);
            for (int oi = 0; oi < it->option_count && oi < MCODE_MAX_QUESTION_OPTIONS; ++oi) {
                yyjson_mut_val *oo = yyjson_mut_obj(doc);
                rjson_add_utf8(doc, oo, "label", it->options[oi].label);
                rjson_add_utf8(doc, oo, "value", it->options[oi].value);
                rjson_add_utf8(doc, oo, "description", it->options[oi].description);
                yyjson_mut_arr_append(opts, oo);
            }
            yyjson_mut_arr_append(items, io);
        }
        yyjson_mut_obj_add_val(doc, o, "pending_question", qo);
    }

    yyjson_mut_val *qarr = yyjson_mut_arr(doc);
    for (int qi = 0; qi < t->queued_count; ++qi) {
        const mcode_queued_msg *qm = &t->queued_msgs[qi];
        yyjson_mut_val *qobj = yyjson_mut_obj(doc);
        rjson_add_utf8(doc, qobj, "id", qm->id);
        rjson_add_utf8(doc, qobj, "text", mcode_str_cstr(&qm->text));
        yyjson_mut_obj_add_sint(doc, qobj, "created_at", qm->created_at);
        if (qm->images.count > 0) {
            yyjson_mut_val *qimgs = yyjson_mut_arr(doc);
            for (int ii = 0; ii < qm->images.count; ++ii) {
                if (qm->images.items[ii][0]) {
                    rjson_arr_add_utf8(doc, qimgs, qm->images.items[ii]);
                }
            }
            yyjson_mut_obj_add_val(doc, qobj, "images", qimgs);
        }
        yyjson_mut_arr_append(qarr, qobj);
    }
    yyjson_mut_obj_add_val(doc, o, "queued_msgs", qarr);

    if (t->steer_pending) {
        rjson_add_utf8(doc, o, "pending_steer", mcode_str_cstr(&t->pending_steer));
        if (t->pending_steer_images.count > 0) {
            yyjson_mut_val *psimgs = yyjson_mut_arr(doc);
            for (int ii = 0; ii < t->pending_steer_images.count; ++ii) {
                if (t->pending_steer_images.items[ii][0]) {
                    rjson_arr_add_utf8(doc, psimgs, t->pending_steer_images.items[ii]);
                }
            }
            yyjson_mut_obj_add_val(doc, o, "pending_steer_images", psimgs);
        }
    }

    return o;
}

yyjson_mut_val *mcode_remote_json_question_answers(yyjson_mut_doc *doc,
                                                   const mcode_pending_question *pq) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    if (!arr || !pq) return arr;
    for (int i = 0; i < pq->count && i < MCODE_MAX_QUESTIONS; ++i) {
        yyjson_mut_val *ao = yyjson_mut_obj(doc);
        rjson_add_utf8(doc, ao, "id", pq->items[i].id);
        yyjson_mut_obj_add_uint(doc, ao, "selected_mask", pq->items[i].selected_mask);
        rjson_add_utf8(doc, ao, "other_text", pq->items[i].other_text);
        yyjson_mut_arr_append(arr, ao);
    }
    return arr;
}

void mcode_remote_apply_project_config(mcode_project *dst, yyjson_val *obj) {
    if (!dst || !yyjson_is_obj(obj)) return;
    yyjson_val *acts = yyjson_obj_get(obj, "actions");
    if (yyjson_is_arr(acts)) {
        dst->action_count = 0;
        size_t i = 0, max = 0;
        yyjson_val *av = NULL;
        yyjson_arr_foreach(acts, i, max, av) {
            if (dst->action_count >= MCODE_MAX_QUICK_ACTIONS) break;
            if (!yyjson_is_obj(av)) continue;
            const char *name = jstr(av, "name", "");
            const char *cmd = jstr(av, "command", "");
            if (!name[0] && !cmd[0]) continue;
            mcode_quick_action *a = &dst->actions[dst->action_count++];
            snprintf(a->name, sizeof a->name, "%s", name[0] ? name : "Action");
            snprintf(a->command, sizeof a->command, "%s", cmd);
        }
    }
    yyjson_val *ci = yyjson_obj_get(obj, "custom_instructions");
    if (yyjson_is_str(ci)) {
        snprintf(dst->custom_instructions, sizeof dst->custom_instructions, "%s",
                 yyjson_get_str(ci));
    }
    yyjson_val *ev = yyjson_obj_get(obj, "env_vars");
    if (yyjson_is_str(ev)) {
        snprintf(dst->env_vars, sizeof dst->env_vars, "%s", yyjson_get_str(ev));
    }
    yyjson_val *mcp = yyjson_obj_get(obj, "mcp_config_path");
    if (yyjson_is_str(mcp)) {
        snprintf(dst->mcp_config_path, sizeof dst->mcp_config_path, "%s",
                 yyjson_get_str(mcp));
    }
}

void mcode_remote_apply_project(mcode_project *dst, yyjson_val *obj,
                                const char *worker_id, const char *worker_name) {
    if (!dst || !yyjson_is_obj(obj)) return;
    const char *rid = jstr(obj, "id", "");
    mcode_remote_make_local_id(worker_id, rid, dst->id, sizeof dst->id);
    snprintf(dst->remote_worker_id, sizeof dst->remote_worker_id, "%s", worker_id ? worker_id : "");
    snprintf(dst->remote_worker_name, sizeof dst->remote_worker_name, "%s", worker_name ? worker_name : "");
    snprintf(dst->remote_project_id, sizeof dst->remote_project_id, "%s", rid);
    snprintf(dst->name, sizeof dst->name, "%s", jstr(obj, "name", "Project"));
    snprintf(dst->path, sizeof dst->path, "%s", jstr(obj, "path", ""));
    snprintf(dst->default_branch, sizeof dst->default_branch, "%s", jstr(obj, "default_branch", ""));
    snprintf(dst->remote_url, sizeof dst->remote_url, "%s", jstr(obj, "remote_url", ""));
    dst->is_git_repo = jbool(obj, "is_git_repo", false);
    dst->open_cursor_exhausted = true;
    /* Keep unsent local edits or in-flight RPC changes from being clobbered by stale snapshots. */
    if (!dst->remote_config_dirty && !dst->remote_config_pending_req[0]) {
        mcode_remote_apply_project_config(dst, obj);
    }
}

void mcode_remote_apply_thread_header(mcode_thread *dst, yyjson_val *obj,
                                      const char *worker_id, const char *worker_name) {
    if (!dst || !yyjson_is_obj(obj)) return;
    const char *rid = jstr(obj, "id", "");
    const char *rpid = jstr(obj, "project_id", "");
    mcode_remote_make_local_id(worker_id, rid, dst->id, sizeof dst->id);
    mcode_remote_make_local_id(worker_id, rpid, dst->project_id, sizeof dst->project_id);
    snprintf(dst->remote_worker_id, sizeof dst->remote_worker_id, "%s", worker_id ? worker_id : "");
    snprintf(dst->remote_worker_name, sizeof dst->remote_worker_name, "%s", worker_name ? worker_name : "");
    snprintf(dst->remote_thread_id, sizeof dst->remote_thread_id, "%s", rid);

    snprintf(dst->title, sizeof dst->title, "%s", jstr(obj, "title", "New thread"));
    int agent = (int)ji64(obj, "agent", (int)APP_AGENT_CODEX);
    if (agent >= 0 && agent < APP_AGENT_COUNT) dst->agent = (app_agent_kind)agent;
    snprintf(dst->model, sizeof dst->model, "%s", jstr(obj, "model", ""));
    snprintf(dst->reasoning_effort, sizeof dst->reasoning_effort, "%s", jstr(obj, "reasoning_effort", ""));
    int sm = (int)ji64(obj, "speed_mode", 0);
    if (sm >= 0 && sm <= MCODE_SPEED_FAST) dst->speed_mode = (mcode_speed_mode)sm;
    int pm = (int)ji64(obj, "perm_mode", (int)MCODE_PERM_ACCEPT_EDITS);
    if (pm >= 0 && pm < APP_PERM_COUNT) dst->perm_mode = (mcode_permission_mode)pm;
    dst->auto_approve = jbool(obj, "auto_approve", false);
    snprintf(dst->workdir, sizeof dst->workdir, "%s", jstr(obj, "workdir", ""));
    snprintf(dst->branch, sizeof dst->branch, "%s", jstr(obj, "branch", ""));
    int st = (int)ji64(obj, "state", (int)MCODE_THREAD_ACTIVE);
    if (st >= 0 && st <= MCODE_THREAD_SETTLED) dst->state = (mcode_thread_state)st;
    dst->created_at = ji64(obj, "created_at", dst->created_at);
    dst->updated_at = ji64(obj, "updated_at", dst->updated_at);
    dst->stored_turn_count = (int)ji64(obj, "turn_count", 0);
    dst->last_turn_failed = jbool(obj, "last_turn_failed", false);
    dst->remote_running = jbool(obj, "running", false);
    if (yyjson_obj_get(obj, "queued_count")) {
        int qc = (int)ji64(obj, "queued_count", 0);
        dst->remote_queued_count = qc > 0 ? qc : 0;
    }
    snprintf(dst->status_text, sizeof dst->status_text, "%s", jstr(obj, "status_text", ""));
    dst->is_draft = false;
    dst->in_db = false;
}

void mcode_remote_apply_thread_full_ex(mcode_thread *dst, yyjson_val *obj,
                                       const char *worker_id, const char *worker_name,
                                       bool apply_queue) {
    if (!dst || !yyjson_is_obj(obj)) return;
    mcode_remote_apply_thread_header(dst, obj, worker_id, worker_name);

    /* Free existing turns cleanly */
    for (int i = 0; i < dst->turn_count; ++i) {
        mcode_turn_free(&dst->turns[i]);
    }
    free(dst->turns);
    dst->turns = NULL;
    dst->turn_count = 0;
    dst->turn_cap = 0;

    double now = mcode_now_mono();
    yyjson_val *turns_arr = yyjson_obj_get(obj, "turns");
    if (yyjson_is_arr(turns_arr)) {
        size_t ti = 0, tmax = 0;
        yyjson_val *tv = NULL;
        yyjson_arr_foreach(turns_arr, ti, tmax, tv) {
            if (!yyjson_is_obj(tv)) continue;
            mcode_turn *tr = mcode_thread_add_turn(dst, jstr(tv, "prompt", ""));
            if (!tr) break;
            tr->created_at = ji64(tv, "created_at", 0);
            tr->duration_sec = (float)jnum(tv, "duration_sec", 0.0);
            tr->running = jbool(tv, "running", false);
            tr->started_mono = tr->running ? (now - (double)tr->duration_sec) : 0.0;
            tr->failed = jbool(tv, "failed", false);
            tr->steered = jbool(tv, "steered", false);
            tr->input_tokens = ji64(tv, "input_tokens", 0);
            tr->output_tokens = ji64(tv, "output_tokens", 0);
            tr->cached_tokens = ji64(tv, "cached_tokens", 0);
            tr->context_tokens = ji64(tv, "context_tokens", 0);
            tr->context_window = ji64(tv, "context_window", 0);
            tr->cost_usd = jnum(tv, "cost_usd", 0.0);
            snprintf(tr->plan_title, sizeof tr->plan_title, "%s", jstr(tv, "plan_title", ""));
            yyjson_val *pimgs = yyjson_obj_get(tv, "prompt_images");
            if (yyjson_is_arr(pimgs)) {
                size_t pi = 0, pmax = 0;
                yyjson_val *pv = NULL;
                yyjson_arr_foreach(pimgs, pi, pmax, pv) {
                    if (yyjson_is_str(pv)) {
                        (void)mcode_image_list_add(&tr->prompt_images, yyjson_get_str(pv));
                    }
                }
            }

            yyjson_val *plans = yyjson_obj_get(tv, "plan_steps");
            if (yyjson_is_arr(plans)) {
                size_t n = yyjson_arr_size(plans);
                if (n > MCODE_MAX_PLAN_STEPS) n = MCODE_MAX_PLAN_STEPS;
                if (n > 0) {
                    tr->plan_steps = (mcode_plan_step *)calloc(n, sizeof *tr->plan_steps);
                    if (tr->plan_steps) {
                        size_t pi = 0, pmax = 0;
                        yyjson_val *pv = NULL;
                        yyjson_arr_foreach(plans, pi, pmax, pv) {
                            if (tr->plan_step_count >= (int)n) break;
                            if (!yyjson_is_obj(pv)) continue;
                            mcode_plan_step *ps = &tr->plan_steps[tr->plan_step_count++];
                            snprintf(ps->title, sizeof ps->title, "%s", jstr(pv, "title", ""));
                            snprintf(ps->detail, sizeof ps->detail, "%s", jstr(pv, "detail", ""));
                            ps->status = (cui_task_status)ji64(pv, "status", 0);
                        }
                    }
                }
            }

            yyjson_val *blocks = yyjson_obj_get(tv, "blocks");
            if (yyjson_is_arr(blocks)) {
                size_t bi = 0, bmax = 0;
                yyjson_val *bv = NULL;
                yyjson_arr_foreach(blocks, bi, bmax, bv) {
                    if (!yyjson_is_obj(bv)) continue;
                    int kind = (int)ji64(bv, "kind", 0);
                    if (kind < 0 || kind > MCODE_BLOCK_NOTICE) kind = MCODE_BLOCK_TEXT;
                    mcode_block *b = mcode_turn_add_block(tr, (mcode_block_kind)kind);
                    if (!b) break;
                    mcode_str_set(&b->text, jstr(bv, "text", ""));
                    b->thinking = jbool(bv, "thinking", false);
                    snprintf(b->tool_id, sizeof b->tool_id, "%s", jstr(bv, "tool_id", ""));
                    snprintf(b->tool_name, sizeof b->tool_name, "%s", jstr(bv, "tool_name", ""));
                    snprintf(b->tool_detail, sizeof b->tool_detail, "%s", jstr(bv, "tool_detail", ""));
                    mcode_str_set(&b->input, jstr(bv, "input", ""));
                    mcode_str_set(&b->output, jstr(bv, "output", ""));
                    b->status = (cui_task_status)ji64(bv, "status", 0);
                    snprintf(b->image_path, sizeof b->image_path, "%s", jstr(bv, "image_path", ""));
                    yyjson_val *bimgs = yyjson_obj_get(bv, "images");
                    if (yyjson_is_arr(bimgs)) {
                        size_t si = 0, smax = 0;
                        yyjson_val *sv = NULL;
                        yyjson_arr_foreach(bimgs, si, smax, sv) {
                            if (yyjson_is_str(sv)) {
                                (void)mcode_image_list_add(&b->images, yyjson_get_str(sv));
                            }
                        }
                    }
                    b->notice_tone = (cui_tone)ji64(bv, "notice_tone", 0);
                    b->duration_sec = (float)jnum(bv, "duration_sec", 0.0);
                }
            }
        }
    }

    /* Pending approval */
    memset(&dst->pending_approval, 0, sizeof dst->pending_approval);
    yyjson_val *ao = yyjson_obj_get(obj, "pending_approval");
    if (yyjson_is_obj(ao)) {
        dst->pending_approval.active = true;
        snprintf(dst->pending_approval.title, sizeof dst->pending_approval.title, "%s", jstr(ao, "title", ""));
        snprintf(dst->pending_approval.tool_name, sizeof dst->pending_approval.tool_name, "%s", jstr(ao, "tool_name", ""));
        snprintf(dst->pending_approval.command, sizeof dst->pending_approval.command, "%s", jstr(ao, "command", ""));
        snprintf(dst->pending_approval.reason, sizeof dst->pending_approval.reason, "%s", jstr(ao, "reason", ""));
        snprintf(dst->pending_approval.details, sizeof dst->pending_approval.details, "%s", jstr(ao, "details", ""));
        dst->pending_approval.can_allow_session = jbool(ao, "can_allow_session", false);
    }

    /* Pending question: preserve in-progress local user selections when IDs match */
    mcode_pending_question prev_q = dst->pending_question;
    memset(&dst->pending_question, 0, sizeof dst->pending_question);
    yyjson_val *qo = yyjson_obj_get(obj, "pending_question");
    if (yyjson_is_obj(qo)) {
        yyjson_val *items = yyjson_obj_get(qo, "items");
        if (yyjson_is_arr(items) && yyjson_arr_size(items) > 0) {
            dst->pending_question.active = true;
            dst->pending_question.is_async = jbool(qo, "is_async", false);
            size_t qi = 0, qmax = 0;
            yyjson_val *iv = NULL;
            yyjson_arr_foreach(items, qi, qmax, iv) {
                if (dst->pending_question.count >= MCODE_MAX_QUESTIONS) break;
                if (!yyjson_is_obj(iv)) continue;
                mcode_question_item *it = &dst->pending_question.items[dst->pending_question.count++];
                snprintf(it->id, sizeof it->id, "%s", jstr(iv, "id", ""));
                snprintf(it->other_id, sizeof it->other_id, "%s", jstr(iv, "other_id", ""));
                snprintf(it->header, sizeof it->header, "%s", jstr(iv, "header", ""));
                snprintf(it->question, sizeof it->question, "%s", jstr(iv, "question", ""));
                it->multi_select = jbool(iv, "multi_select", false);
                it->allow_other = jbool(iv, "allow_other", false);
                it->is_secret = jbool(iv, "is_secret", false);
                it->value_kind = (mcode_question_value_kind)ji64(iv, "value_kind", 0);
                yyjson_val *opts = yyjson_obj_get(iv, "options");
                if (yyjson_is_arr(opts)) {
                    size_t oi = 0, omax = 0;
                    yyjson_val *ov = NULL;
                    yyjson_arr_foreach(opts, oi, omax, ov) {
                        if (it->option_count >= MCODE_MAX_QUESTION_OPTIONS) break;
                        if (!yyjson_is_obj(ov)) continue;
                        mcode_question_option *op = &it->options[it->option_count++];
                        snprintf(op->label, sizeof op->label, "%s", jstr(ov, "label", ""));
                        snprintf(op->value, sizeof op->value, "%s", jstr(ov, "value", ""));
                        snprintf(op->description, sizeof op->description, "%s", jstr(ov, "description", ""));
                    }
                }
                if (prev_q.active) {
                    for (int pi = 0; pi < prev_q.count; ++pi) {
                        if (strcmp(prev_q.items[pi].id, it->id) == 0 &&
                            strcmp(prev_q.items[pi].question, it->question) == 0) {
                            it->selected_mask = prev_q.items[pi].selected_mask;
                            snprintf(it->other_text, sizeof it->other_text, "%s", prev_q.items[pi].other_text);
                            break;
                        }
                    }
                }
            }
        }
    }

    if (apply_queue) {
        yyjson_val *qarr = yyjson_obj_get(obj, "queued_msgs");
        if (yyjson_is_arr(qarr)) {
            mcode_thread_queue_clear(dst);
            size_t qi = 0, qmax = 0;
            yyjson_val *qv = NULL;
            yyjson_arr_foreach(qarr, qi, qmax, qv) {
                if (!yyjson_is_obj(qv)) continue;
                const char *qid = jstr(qv, "id", "");
                const char *qtxt = jstr(qv, "text", "");
                int64_t qts = ji64(qv, "created_at", 0);
                mcode_image_list qimgs;
                mcode_image_list_init(&qimgs);
                yyjson_val *iarr = yyjson_obj_get(qv, "images");
                if (yyjson_is_arr(iarr)) {
                    size_t ii = 0, imax = 0;
                    yyjson_val *iv = NULL;
                    yyjson_arr_foreach(iarr, ii, imax, iv) {
                        if (yyjson_is_str(iv)) {
                            (void)mcode_image_list_add(&qimgs, yyjson_get_str(iv));
                        }
                    }
                }
                mcode_queued_msg *qm = mcode_thread_queue_push_ex(
                    dst, qtxt, (const char *const *)qimgs.items, qimgs.count);
                if (qm) {
                    if (qid[0]) snprintf(qm->id, sizeof qm->id, "%s", qid);
                    if (qts > 0) qm->created_at = qts;
                }
                mcode_image_list_free(&qimgs);
            }
            dst->queue_paused = jbool(obj, "queue_paused", false);
            dst->remote_queued_count = dst->queued_count;
        }

        yyjson_val *spv = yyjson_obj_get(obj, "steer_pending");
        if (yyjson_is_bool(spv)) {
            dst->steer_pending = yyjson_get_bool(spv);
            mcode_str_clear(&dst->pending_steer);
            mcode_image_list_clear(&dst->pending_steer_images);
            if (dst->steer_pending) {
                mcode_str_set(&dst->pending_steer, jstr(obj, "pending_steer", ""));
                yyjson_val *psimgs = yyjson_obj_get(obj, "pending_steer_images");
                if (yyjson_is_arr(psimgs)) {
                    size_t ii = 0, imax = 0;
                    yyjson_val *iv = NULL;
                    yyjson_arr_foreach(psimgs, ii, imax, iv) {
                        if (yyjson_is_str(iv)) {
                            (void)mcode_image_list_add(&dst->pending_steer_images, yyjson_get_str(iv));
                        }
                    }
                }
            }
        }
    }

    dst->turns_loaded = true;
    dst->stored_turn_count = dst->turn_count;
    dst->remote_hydrated = true;
    dst->remote_hydrating = false;
}

void mcode_remote_apply_thread_full(mcode_thread *dst, yyjson_val *obj,
                                    const char *worker_id, const char *worker_name) {
    mcode_remote_apply_thread_full_ex(dst, obj, worker_id, worker_name, true);
}

void mcode_remote_apply_question_answers(mcode_pending_question *pq, yyjson_val *answers_arr) {
    if (!pq || !yyjson_is_arr(answers_arr)) return;
    size_t i = 0, max = 0;
    yyjson_val *av = NULL;
    yyjson_arr_foreach(answers_arr, i, max, av) {
        if (!yyjson_is_obj(av)) continue;
        const char *id = jstr(av, "id", "");
        int target = -1;
        if (id[0]) {
            for (int k = 0; k < pq->count; ++k) {
                if (strcmp(pq->items[k].id, id) == 0) { target = k; break; }
            }
        }
        if (target < 0 && (int)i < pq->count) target = (int)i;
        if (target < 0 || target >= pq->count) continue;
        yyjson_val *mask_v = yyjson_obj_get(av, "selected_mask");
        if (yyjson_is_uint(mask_v)) pq->items[target].selected_mask = (uint32_t)yyjson_get_uint(mask_v);
        else if (yyjson_is_sint(mask_v)) pq->items[target].selected_mask = (uint32_t)yyjson_get_sint(mask_v);
        snprintf(pq->items[target].other_text, sizeof pq->items[target].other_text,
                 "%s", jstr(av, "other_text", ""));
    }
}

yyjson_mut_val *mcode_remote_json_diff_file(yyjson_mut_doc *doc, const mcode_diff_file *f) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    if (!o || !f) return o;
    rjson_add_utf8(doc, o, "path", f->path);
    rjson_add_utf8(doc, o, "status", f->status);
    yyjson_mut_obj_add_int(doc, o, "added", f->added);
    yyjson_mut_obj_add_int(doc, o, "removed", f->removed);
    yyjson_mut_obj_add_bool(doc, o, "untracked", f->untracked);
    yyjson_mut_obj_add_bool(doc, o, "staged", f->staged);
    yyjson_mut_obj_add_bool(doc, o, "unstaged", f->unstaged);
    yyjson_mut_obj_add_bool(doc, o, "conflicted", f->conflicted);
    return o;
}

bool mcode_remote_parse_diff_file(yyjson_val *obj, mcode_diff_file *out) {
    if (!yyjson_is_obj(obj) || !out) return false;
    const char *p = jstr(obj, "path", "");
    if (!p[0]) return false;
    memset(out, 0, sizeof *out);
    snprintf(out->path, sizeof out->path, "%s", p);
    snprintf(out->status, sizeof out->status, "%s", jstr(obj, "status", "M"));
    out->added = (int)ji64(obj, "added", 0);
    out->removed = (int)ji64(obj, "removed", 0);
    out->untracked = jbool(obj, "untracked", false);
    out->staged = jbool(obj, "staged", false);
    out->unstaged = jbool(obj, "unstaged", false);
    out->conflicted = jbool(obj, "conflicted", false);
    return true;
}

yyjson_mut_val *mcode_remote_json_sync_status(yyjson_mut_doc *doc, const mcode_git_sync_status *st) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    if (!o || !st) return o;
    yyjson_mut_obj_add_bool(doc, o, "valid", st->valid);
    yyjson_mut_obj_add_bool(doc, o, "is_unborn", st->is_unborn);
    yyjson_mut_obj_add_bool(doc, o, "is_detached", st->is_detached);
    yyjson_mut_obj_add_bool(doc, o, "has_remote", st->has_remote);
    yyjson_mut_obj_add_bool(doc, o, "has_upstream", st->has_upstream);
    yyjson_mut_obj_add_bool(doc, o, "upstream_gone", st->upstream_gone);
    rjson_add_utf8(doc, o, "branch", st->branch);
    rjson_add_utf8(doc, o, "upstream", st->upstream);
    rjson_add_utf8(doc, o, "remote", st->remote);
    yyjson_mut_obj_add_int(doc, o, "ahead", st->ahead);
    yyjson_mut_obj_add_int(doc, o, "behind", st->behind);
    return o;
}

void mcode_remote_parse_sync_status(yyjson_val *obj, mcode_git_sync_status *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!yyjson_is_obj(obj)) return;
    out->valid = jbool(obj, "valid", false);
    out->is_unborn = jbool(obj, "is_unborn", false);
    out->is_detached = jbool(obj, "is_detached", false);
    out->has_remote = jbool(obj, "has_remote", false);
    out->has_upstream = jbool(obj, "has_upstream", false);
    out->upstream_gone = jbool(obj, "upstream_gone", false);
    snprintf(out->branch, sizeof out->branch, "%s", jstr(obj, "branch", ""));
    snprintf(out->upstream, sizeof out->upstream, "%s", jstr(obj, "upstream", ""));
    snprintf(out->remote, sizeof out->remote, "%s", jstr(obj, "remote", ""));
    out->ahead = (int)ji64(obj, "ahead", 0);
    out->behind = (int)ji64(obj, "behind", 0);
}

yyjson_mut_val *mcode_remote_json_dir_entries(yyjson_mut_doc *doc,
                                             const mcode_dir_entry *entries, int count) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    if (!arr || !entries || count <= 0) return arr;
    for (int i = 0; i < count; ++i) {
        yyjson_mut_val *o = yyjson_mut_obj(doc);
        rjson_add_utf8(doc, o, "name", entries[i].name);
        yyjson_mut_obj_add_bool(doc, o, "dir", entries[i].is_dir);
        yyjson_mut_arr_append(arr, o);
    }
    return arr;
}

int mcode_remote_parse_dir_entries(yyjson_val *arr, mcode_dir_entry **out_entries) {
    if (out_entries) *out_entries = NULL;
    if (!yyjson_is_arr(arr) || !out_entries) return 0;
    size_t n = yyjson_arr_size(arr);
    if (n == 0) return 0;
    if (n > 2048) n = 2048;
    mcode_dir_entry *list = malloc(n * sizeof *list);
    if (!list) return 0;
    int count = 0;
    size_t i = 0, max = 0;
    yyjson_val *v = NULL;
    yyjson_arr_foreach(arr, i, max, v) {
        if ((size_t)count >= n) break;
        if (!yyjson_is_obj(v)) continue;
        const char *name = jstr(v, "name", "");
        if (!name[0]) continue;
        memset(&list[count], 0, sizeof list[count]);
        snprintf(list[count].name, sizeof list[count].name, "%s", name);
        list[count].is_dir = jbool(v, "dir", false);
        count++;
    }
    if (count == 0) {
        free(list);
        return 0;
    }
    *out_entries = list;
    return count;
}

yyjson_mut_val *mcode_remote_json_git_branch(yyjson_mut_doc *doc, const mcode_git_branch *b) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    if (!o || !b) return o;
    rjson_add_utf8(doc, o, "name", b->name);
    yyjson_mut_obj_add_bool(doc, o, "is_current", b->is_current);
    yyjson_mut_obj_add_bool(doc, o, "is_remote", b->is_remote);
    rjson_add_utf8(doc, o, "upstream", b->upstream);
    return o;
}

bool mcode_remote_parse_git_branch(yyjson_val *obj, mcode_git_branch *out) {
    if (!yyjson_is_obj(obj) || !out) return false;
    const char *n = jstr(obj, "name", "");
    if (!n[0]) return false;
    memset(out, 0, sizeof *out);
    snprintf(out->name, sizeof out->name, "%s", n);
    out->is_current = jbool(obj, "is_current", false);
    out->is_remote = jbool(obj, "is_remote", false);
    snprintf(out->upstream, sizeof out->upstream, "%s", jstr(obj, "upstream", ""));
    return true;
}

yyjson_mut_val *mcode_remote_json_git_stash(yyjson_mut_doc *doc, const mcode_git_stash_entry *s) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    if (!o || !s) return o;
    rjson_add_utf8(doc, o, "ref", s->ref);
    rjson_add_utf8(doc, o, "message", s->message);
    rjson_add_utf8(doc, o, "date", s->date);
    return o;
}

bool mcode_remote_parse_git_stash(yyjson_val *obj, mcode_git_stash_entry *out) {
    if (!yyjson_is_obj(obj) || !out) return false;
    const char *r = jstr(obj, "ref", "");
    if (!r[0]) return false;
    memset(out, 0, sizeof *out);
    snprintf(out->ref, sizeof out->ref, "%s", r);
    snprintf(out->message, sizeof out->message, "%s", jstr(obj, "message", ""));
    snprintf(out->date, sizeof out->date, "%s", jstr(obj, "date", ""));
    return true;
}

yyjson_mut_val *mcode_remote_json_git_commit(yyjson_mut_doc *doc, const mcode_git_commit *c) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    if (!o || !c) return o;
    rjson_add_utf8(doc, o, "hash", c->hash);
    rjson_add_utf8(doc, o, "short_hash", c->short_hash);
    rjson_add_utf8(doc, o, "subject", c->subject);
    rjson_add_utf8(doc, o, "author", c->author);
    rjson_add_utf8(doc, o, "date", c->date);
    return o;
}

bool mcode_remote_parse_git_commit(yyjson_val *obj, mcode_git_commit *out) {
    if (!yyjson_is_obj(obj) || !out) return false;
    const char *h = jstr(obj, "hash", "");
    if (!h[0]) return false;
    memset(out, 0, sizeof *out);
    snprintf(out->hash, sizeof out->hash, "%s", h);
    snprintf(out->short_hash, sizeof out->short_hash, "%s", jstr(obj, "short_hash", ""));
    snprintf(out->subject, sizeof out->subject, "%s", jstr(obj, "subject", ""));
    snprintf(out->author, sizeof out->author, "%s", jstr(obj, "author", ""));
    snprintf(out->date, sizeof out->date, "%s", jstr(obj, "date", ""));
    return true;
}

yyjson_mut_val *mcode_remote_json_git_worktree(yyjson_mut_doc *doc, const mcode_git_worktree *w) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    if (!o || !w) return o;
    rjson_add_utf8(doc, o, "path", w->path);
    rjson_add_utf8(doc, o, "branch", w->branch);
    rjson_add_utf8(doc, o, "head", w->head);
    yyjson_mut_obj_add_bool(doc, o, "is_main", w->is_main);
    yyjson_mut_obj_add_bool(doc, o, "is_bare", w->is_bare);
    return o;
}

bool mcode_remote_parse_git_worktree(yyjson_val *obj, mcode_git_worktree *out) {
    if (!yyjson_is_obj(obj) || !out) return false;
    const char *p = jstr(obj, "path", "");
    if (!p[0]) return false;
    memset(out, 0, sizeof *out);
    snprintf(out->path, sizeof out->path, "%s", p);
    snprintf(out->branch, sizeof out->branch, "%s", jstr(obj, "branch", ""));
    snprintf(out->head, sizeof out->head, "%s", jstr(obj, "head", ""));
    out->is_main = jbool(obj, "is_main", false);
    out->is_bare = jbool(obj, "is_bare", false);
    return true;
}

yyjson_mut_val *mcode_remote_json_search_hit(yyjson_mut_doc *doc, const mcode_search_hit *h) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    if (!o || !h) return o;
    rjson_add_utf8(doc, o, "rel_path", h->rel_path);
    yyjson_mut_obj_add_int(doc, o, "line", h->line);
    yyjson_mut_obj_add_int(doc, o, "col", h->col);
    rjson_add_utf8(doc, o, "snippet", h->snippet);
    return o;
}

bool mcode_remote_parse_search_hit(yyjson_val *obj, mcode_search_hit *out) {
    if (!yyjson_is_obj(obj) || !out) return false;
    const char *p = jstr(obj, "rel_path", "");
    if (!p[0]) return false;
    memset(out, 0, sizeof *out);
    snprintf(out->rel_path, sizeof out->rel_path, "%s", p);
    out->line = (int)ji64(obj, "line", 1);
    out->col = (int)ji64(obj, "col", 1);
    snprintf(out->snippet, sizeof out->snippet, "%s", jstr(obj, "snippet", ""));
    return true;
}

const char *mcode_remote_git_op_name(mcode_git_op_kind kind) {
    switch (kind) {
    case MCODE_GIT_OP_SYNC:    return "sync";
    case MCODE_GIT_OP_PUBLISH: return "publish";
    case MCODE_GIT_OP_PUSH:    return "push";
    case MCODE_GIT_OP_PULL:    return "pull";
    case MCODE_GIT_OP_FETCH:   return "fetch";
    default:                   return "";
    }
}

mcode_git_op_kind mcode_remote_git_op_from_name(const char *name) {
    if (!name || !name[0]) return MCODE_GIT_OP_NONE;
    if (strcmp(name, "sync") == 0)    return MCODE_GIT_OP_SYNC;
    if (strcmp(name, "publish") == 0) return MCODE_GIT_OP_PUBLISH;
    if (strcmp(name, "push") == 0)    return MCODE_GIT_OP_PUSH;
    if (strcmp(name, "pull") == 0)    return MCODE_GIT_OP_PULL;
    if (strcmp(name, "fetch") == 0)   return MCODE_GIT_OP_FETCH;
    return MCODE_GIT_OP_NONE;
}

/* =========================================================================
 * Cross-OS Antigravity (go-keyring `gemini` / `antigravity`) Credential Sync
 * ========================================================================= */

static void agy_zero(void *ptr, size_t len) {
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) *p++ = 0;
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int hex_val(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

char *mcode_b64_encode_alloc(const uint8_t *raw, size_t raw_len, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (raw_len == 0) {
        char *empty = (char *)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    if (!raw || raw_len > (SIZE_MAX - 4) / 4 * 3) return NULL;
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t b64_len = ((raw_len + 2) / 3) * 4;
    char *out = (char *)malloc(b64_len + 1);
    if (!out) return NULL;
    char *p = out;
    for (size_t i = 0; i < raw_len; i += 3) {
        uint32_t v = (uint32_t)raw[i] << 16;
        if (i + 1 < raw_len) v |= (uint32_t)raw[i + 1] << 8;
        if (i + 2 < raw_len) v |= (uint32_t)raw[i + 2];
        *p++ = tbl[(v >> 18) & 0x3f];
        *p++ = tbl[(v >> 12) & 0x3f];
        *p++ = (i + 1 < raw_len) ? tbl[(v >> 6) & 0x3f] : '=';
        *p++ = (i + 2 < raw_len) ? tbl[v & 0x3f] : '=';
    }
    *p = '\0';
    if (out_len) *out_len = b64_len;
    return out;
}

uint8_t *mcode_b64_decode_alloc(const char *b64, size_t b64_len, size_t max_out, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (b64_len == 0) {
        uint8_t *empty = (uint8_t *)malloc(1);
        if (empty) empty[0] = 0;
        return empty;
    }
    if (!b64 || (b64_len % 4) != 0) return NULL;
    size_t cap = (b64_len / 4) * 3;
    if (b64[b64_len - 1] == '=') cap--;
    if (b64[b64_len - 2] == '=') cap--;
    if (max_out > 0 && cap > max_out) return NULL;
    uint8_t *out = (uint8_t *)malloc(cap + 1);
    if (!out) return NULL;
    size_t n = 0;
    for (size_t i = 0; i < b64_len; i += 4) {
        int v0 = b64_val((unsigned char)b64[i]);
        int v1 = b64_val((unsigned char)b64[i + 1]);
        if (v0 < 0 || v1 < 0) { free(out); return NULL; }
        bool pad2 = (b64[i + 2] == '=');
        bool pad3 = (b64[i + 3] == '=');
        if (pad2 && !pad3) { free(out); return NULL; }
        if ((pad2 || pad3) && (i + 4 < b64_len)) { free(out); return NULL; }
        int v2 = pad2 ? 0 : b64_val((unsigned char)b64[i + 2]);
        int v3 = pad3 ? 0 : b64_val((unsigned char)b64[i + 3]);
        if ((!pad2 && v2 < 0) || (!pad3 && v3 < 0)) { free(out); return NULL; }
        out[n++] = (uint8_t)((v0 << 2) | (v1 >> 4));
        if (!pad2) out[n++] = (uint8_t)(((v1 & 0x0f) << 4) | (v2 >> 2));
        if (!pad3) out[n++] = (uint8_t)(((v2 & 0x03) << 6) | v3);
    }
    out[n] = 0;
    if (out_len) *out_len = n;
    return out;
}

bool mcode_agy_cred_decode(const char *encoded, uint8_t *out, size_t out_cap, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!encoded || !out || out_cap == 0) return false;

    static const char p_b64[] = "go-keyring-base64:";
    static const char p_hex[] = "go-keyring-encoded:";

    if (strncmp(encoded, p_b64, sizeof(p_b64) - 1) == 0) {
        const char *s = encoded + (sizeof(p_b64) - 1);
        size_t slen = strlen(s);
        if (slen == 0 || (slen % 4) != 0) return false;
        size_t n = 0;
        for (size_t i = 0; i < slen; i += 4) {
            int v0 = b64_val((unsigned char)s[i]);
            int v1 = b64_val((unsigned char)s[i + 1]);
            if (v0 < 0 || v1 < 0) return false;
            bool pad2 = (s[i + 2] == '=');
            bool pad3 = (s[i + 3] == '=');
            if (pad2 && !pad3) return false;
            if ((pad2 || pad3) && (i + 4 < slen)) return false;
            int v2 = pad2 ? 0 : b64_val((unsigned char)s[i + 2]);
            int v3 = pad3 ? 0 : b64_val((unsigned char)s[i + 3]);
            if ((!pad2 && v2 < 0) || (!pad3 && v3 < 0)) return false;

            if (n >= out_cap) return false;
            out[n++] = (uint8_t)((v0 << 2) | (v1 >> 4));
            if (!pad2) {
                if (n >= out_cap) return false;
                out[n++] = (uint8_t)(((v1 & 0x0f) << 4) | (v2 >> 2));
            }
            if (!pad3) {
                if (n >= out_cap) return false;
                out[n++] = (uint8_t)(((v2 & 0x03) << 6) | v3);
            }
        }
        if (n == 0 || n > 2560) return false;
        if (out_len) *out_len = n;
        return true;
    }

    if (strncmp(encoded, p_hex, sizeof(p_hex) - 1) == 0) {
        const char *s = encoded + (sizeof(p_hex) - 1);
        size_t slen = strlen(s);
        if (slen == 0 || (slen % 2) != 0) return false;
        size_t n = slen / 2;
        if (n > out_cap || n > 2560) return false;
        for (size_t i = 0; i < n; ++i) {
            int hi = hex_val((unsigned char)s[i * 2]);
            int lo = hex_val((unsigned char)s[i * 2 + 1]);
            if (hi < 0 || lo < 0) return false;
            out[i] = (uint8_t)((hi << 4) | lo);
        }
        if (out_len) *out_len = n;
        return true;
    }

    return false;
}

bool mcode_agy_cred_encode(const uint8_t *raw, size_t raw_len, char *out, size_t out_cap) {
    if (!raw || raw_len == 0 || raw_len > 2560 || !out) return false;
    static const char pfx[] = "go-keyring-base64:";
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t b64_len = ((raw_len + 2) / 3) * 4;
    if ((sizeof(pfx) - 1) + b64_len + 1 > out_cap) return false;

    memcpy(out, pfx, sizeof(pfx) - 1);
    char *p = out + (sizeof(pfx) - 1);
    for (size_t i = 0; i < raw_len; i += 3) {
        uint32_t v = (uint32_t)raw[i] << 16;
        if (i + 1 < raw_len) v |= (uint32_t)raw[i + 1] << 8;
        if (i + 2 < raw_len) v |= (uint32_t)raw[i + 2];
        *p++ = tbl[(v >> 18) & 0x3f];
        *p++ = tbl[(v >> 12) & 0x3f];
        *p++ = (i + 1 < raw_len) ? tbl[(v >> 6) & 0x3f] : '=';
        *p++ = (i + 2 < raw_len) ? tbl[v & 0x3f] : '=';
    }
    *p = '\0';
    return true;
}

#ifndef _WIN32
static void agy_extract_err_line(const char *src, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!src || !src[0] || strstr(src, "go-keyring-") || strchr(src, '{')) return;
    const char *s = src;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
    if (strncmp(s, "security: ", 10) == 0) s += 10;
    size_t n = 0;
    while (s[n] && s[n] != '\r' && s[n] != '\n' && n + 1 < cap) {
        out[n] = s[n];
        ++n;
    }
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t' || out[n - 1] == '.')) --n;
    out[n] = '\0';
}
#endif

bool mcode_agy_keyring_read(char *out_encoded, size_t cap, char *err, size_t err_cap) {
    if (out_encoded && cap) out_encoded[0] = '\0';
    if (err && err_cap) err[0] = '\0';
    if (!out_encoded || cap < 64) return false;

#if defined(_WIN32)
    PCREDENTIALW cred = NULL;
    if (!CredReadW(L"gemini:antigravity", CRED_TYPE_GENERIC, 0, &cred) || !cred) {
        if (err && err_cap) {
            snprintf(err, err_cap, "Antigravity credential not found in Windows Credential Manager.");
        }
        return false;
    }
    bool ok = cred->CredentialBlob && cred->CredentialBlobSize > 0 &&
              cred->CredentialBlobSize <= 2560 &&
              mcode_agy_cred_encode(cred->CredentialBlob, cred->CredentialBlobSize, out_encoded, cap);
    CredFree(cred);
    if (!ok && err && err_cap) {
        snprintf(err, err_cap, "Could not encode Antigravity credential from Windows Credential Manager.");
    }
    return ok;
#elif defined(__APPLE__)
    const char *argv[] = {
        "/usr/bin/security", "find-generic-password", "-s", "gemini", "-a", "antigravity", "-w", NULL
    };
    int ec = -1;
    char *raw = NULL;
    size_t rlen = 0;
    if (!mcode_proc_run_capture(argv, NULL, false, &ec, &raw, &rlen) || ec != 0 || !raw || rlen == 0) {
        if (raw) { agy_zero(raw, rlen); free(raw); }
        if (err && err_cap) {
            snprintf(err, err_cap, "Could not read Antigravity credential from macOS Keychain (check sign-in & Keychain access).");
        }
        return false;
    }
    while (rlen > 0 && (raw[rlen - 1] == '\n' || raw[rlen - 1] == '\r')) raw[--rlen] = '\0';
    uint8_t decoded[2560];
    size_t dlen = 0;
    bool ok = false;
    if (mcode_agy_cred_decode(raw, decoded, sizeof decoded, &dlen)) {
        ok = mcode_agy_cred_encode(decoded, dlen, out_encoded, cap);
    } else if (rlen > 0 && rlen <= 2560) {
        ok = mcode_agy_cred_encode((const uint8_t *)raw, rlen, out_encoded, cap);
    }
    agy_zero(decoded, sizeof decoded);
    agy_zero(raw, rlen);
    free(raw);
    if (!ok && err && err_cap) {
        snprintf(err, err_cap, "Unexpected Antigravity Keychain credential format.");
    }
    return ok;
#else
    const char *argv[] = {
        "secret-tool", "lookup", "service", "gemini", "username", "antigravity", NULL
    };
    int ec = -1;
    char *raw = NULL;
    size_t rlen = 0;
    if (!mcode_proc_run_capture(argv, NULL, false, &ec, &raw, &rlen) || ec != 0 || !raw || rlen == 0) {
        if (raw) { agy_zero(raw, rlen); free(raw); }
        if (err && err_cap) {
            snprintf(err, err_cap, "Could not read Antigravity credential via secret-tool.");
        }
        return false;
    }
    bool ok = mcode_agy_cred_encode((const uint8_t *)raw, rlen, out_encoded, cap);
    agy_zero(raw, rlen);
    free(raw);
    if (!ok && err && err_cap) {
        snprintf(err, err_cap, "Antigravity credential exceeds maximum keyring size.");
    }
    return ok;
#endif
}

bool mcode_agy_keyring_write(const char *encoded, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    uint8_t raw[2560];
    size_t raw_len = 0;
    if (!mcode_agy_cred_decode(encoded, raw, sizeof raw, &raw_len)) {
        agy_zero(raw, sizeof raw);
        if (err && err_cap) snprintf(err, err_cap, "Invalid Antigravity keyring payload.");
        return false;
    }

    char canonical[4096];
    if (!mcode_agy_cred_encode(raw, raw_len, canonical, sizeof canonical)) {
        agy_zero(raw, sizeof raw);
        return false;
    }

    bool ok = false;
#if defined(_WIN32)
    CREDENTIALW cred;
    memset(&cred, 0, sizeof cred);
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = (LPWSTR)L"gemini:antigravity";
    cred.UserName = (LPWSTR)L"antigravity";
    cred.CredentialBlobSize = (DWORD)raw_len;
    cred.CredentialBlob = raw;
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    if (CredWriteW(&cred, 0)) {
        PCREDENTIALW verify = NULL;
        if (CredReadW(L"gemini:antigravity", CRED_TYPE_GENERIC, 0, &verify) && verify) {
            ok = (verify->CredentialBlobSize == raw_len &&
                  verify->CredentialBlob &&
                  memcmp(verify->CredentialBlob, raw, raw_len) == 0);
            CredFree(verify);
        }
    }
    if (!ok && err && err_cap) {
        snprintf(err, err_cap, "Failed to write gemini:antigravity into Windows Credential Manager.");
    }
#elif defined(__APPLE__)
    const char *argv[] = { "/usr/bin/security", "-i", NULL };
    char cmd[4200];
    int n = snprintf(cmd, sizeof cmd,
                     "add-generic-password -U -s gemini -a antigravity -w \"%s\"\n",
                     canonical);
    int ec = -1;
    bool timed_out = false;
    char *out = NULL;
    size_t olen = 0;
    if (n > 0 && (size_t)n < sizeof cmd) {
        ok = mcode_proc_run_capture_stdin(argv, NULL, cmd, (size_t)n,
                                          true, 10000, &ec, &timed_out, &out, &olen) &&
             ec == 0;
    }
    agy_zero(cmd, sizeof cmd);
    if (!ok && err && err_cap) {
        if (timed_out) {
            snprintf(err, err_cap,
                     "Timed out importing Antigravity credential into macOS Keychain (unlock login Keychain on the Mac and retry).");
        } else if (out && (strstr(out, "User interaction is not allowed") || strstr(out, "-25308"))) {
            snprintf(err, err_cap,
                     "Failed to import Antigravity credential: macOS Keychain is locked (unlock login Keychain on the Mac first).");
        } else if (out && (strstr(out, "User canceled") || strstr(out, "-128"))) {
            snprintf(err, err_cap,
                     "Failed to import Antigravity credential: macOS Keychain access was canceled.");
        } else {
            char detail[112] = "";
            if (out) agy_extract_err_line(out, detail, sizeof detail);
            if (detail[0]) {
                snprintf(err, err_cap,
                         "Failed to import Antigravity credential into macOS Keychain (%s).",
                         detail);
            } else {
                snprintf(err, err_cap, "Failed to import Antigravity credential into macOS Keychain.");
            }
        }
    }
    if (out) { agy_zero(out, olen); free(out); }
#else
    const char *argv[] = {
        "secret-tool", "store", "--label=Password for 'antigravity' on 'gemini'",
        "service", "gemini", "username", "antigravity", NULL
    };
    int ec = -1;
    bool timed_out = false;
    char *out = NULL;
    size_t olen = 0;
    ok = mcode_proc_run_capture_stdin(argv, NULL, raw, raw_len,
                                      true, 10000, &ec, &timed_out, &out, &olen) &&
         ec == 0;
    if (!ok && err && err_cap) {
        if (timed_out) {
            snprintf(err, err_cap,
                     "Timed out storing Antigravity credential via secret-tool (unlock keyring and retry).");
        } else {
            char detail[112] = "";
            if (out) agy_extract_err_line(out, detail, sizeof detail);
            if (detail[0]) {
                snprintf(err, err_cap,
                         "Failed to store Antigravity credential via secret-tool (%s).", detail);
            } else {
                snprintf(err, err_cap,
                         "Failed to store Antigravity credential via secret-tool (install libsecret-tools).");
            }
        }
    }
    if (out) { agy_zero(out, olen); free(out); }
#endif

    agy_zero(raw, sizeof raw);
    agy_zero(canonical, sizeof canonical);
    return ok;
}
