#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_remote_proto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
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

yyjson_mut_val *mcode_remote_json_project(yyjson_mut_doc *doc, const mcode_project *p) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    if (!o || !p) return o;
    yyjson_mut_obj_add_strcpy(doc, o, "id", p->id);
    yyjson_mut_obj_add_strcpy(doc, o, "name", p->name);
    yyjson_mut_obj_add_strcpy(doc, o, "path", p->path);
    yyjson_mut_obj_add_strcpy(doc, o, "default_branch", p->default_branch);
    yyjson_mut_obj_add_bool(doc, o, "is_git_repo", p->is_git_repo);
    return o;
}

yyjson_mut_val *mcode_remote_json_thread_header(yyjson_mut_doc *doc, const mcode_thread *t) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    if (!o || !t) return o;
    bool running = mcode_thread_is_running(t);
    bool needs_approval = running && t->pending_approval.active;
    bool needs_question = t->pending_question.active && t->pending_question.count > 0 &&
                          (running || t->pending_question.is_async);

    yyjson_mut_obj_add_strcpy(doc, o, "id", t->id);
    yyjson_mut_obj_add_strcpy(doc, o, "project_id", t->project_id);
    yyjson_mut_obj_add_strcpy(doc, o, "title", t->title);
    yyjson_mut_obj_add_int(doc, o, "agent", (int)t->agent);
    yyjson_mut_obj_add_strcpy(doc, o, "model", t->model);
    yyjson_mut_obj_add_strcpy(doc, o, "reasoning_effort", t->reasoning_effort);
    yyjson_mut_obj_add_int(doc, o, "speed_mode", (int)t->speed_mode);
    yyjson_mut_obj_add_int(doc, o, "perm_mode", (int)t->perm_mode);
    yyjson_mut_obj_add_bool(doc, o, "auto_approve", t->auto_approve);
    yyjson_mut_obj_add_strcpy(doc, o, "workdir", t->workdir);
    yyjson_mut_obj_add_strcpy(doc, o, "branch", t->branch);
    yyjson_mut_obj_add_int(doc, o, "state", (int)t->state);
    yyjson_mut_obj_add_sint(doc, o, "created_at", t->created_at);
    yyjson_mut_obj_add_sint(doc, o, "updated_at", t->updated_at);
    yyjson_mut_obj_add_int(doc, o, "turn_count", mcode_thread_turn_count(t));
    yyjson_mut_obj_add_bool(doc, o, "last_turn_failed", mcode_thread_last_failed(t));
    yyjson_mut_obj_add_bool(doc, o, "running", running);
    yyjson_mut_obj_add_bool(doc, o, "needs_approval", needs_approval);
    yyjson_mut_obj_add_bool(doc, o, "needs_question", needs_question);
    yyjson_mut_obj_add_strcpy(doc, o, "status_text", t->status_text);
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
        yyjson_mut_obj_add_strcpy(doc, to, "prompt", mcode_str_cstr(&tr->prompt));
        yyjson_mut_obj_add_sint(doc, to, "created_at", tr->created_at);
        float dur = tr->duration_sec;
        if (tr->running && tr->started_mono > 0.0) {
            float live = (float)(now - tr->started_mono);
            if (live > dur) dur = live;
        }
        yyjson_mut_obj_add_real(doc, to, "duration_sec", (double)dur);
        yyjson_mut_obj_add_bool(doc, to, "running", tr->running);
        yyjson_mut_obj_add_bool(doc, to, "failed", tr->failed);
        yyjson_mut_obj_add_bool(doc, to, "steered", tr->steered);
        yyjson_mut_obj_add_sint(doc, to, "input_tokens", tr->input_tokens);
        yyjson_mut_obj_add_sint(doc, to, "output_tokens", tr->output_tokens);
        yyjson_mut_obj_add_sint(doc, to, "cached_tokens", tr->cached_tokens);
        yyjson_mut_obj_add_sint(doc, to, "context_tokens", tr->context_tokens);
        yyjson_mut_obj_add_sint(doc, to, "context_window", tr->context_window);
        yyjson_mut_obj_add_real(doc, to, "cost_usd", tr->cost_usd);
        yyjson_mut_obj_add_strcpy(doc, to, "plan_title", tr->plan_title);

        yyjson_mut_val *plans = yyjson_mut_arr(doc);
        yyjson_mut_obj_add_val(doc, to, "plan_steps", plans);
        for (int pi = 0; pi < tr->plan_step_count; ++pi) {
            yyjson_mut_val *po = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, po, "title", tr->plan_steps[pi].title);
            yyjson_mut_obj_add_strcpy(doc, po, "detail", tr->plan_steps[pi].detail);
            yyjson_mut_obj_add_int(doc, po, "status", (int)tr->plan_steps[pi].status);
            yyjson_mut_arr_append(plans, po);
        }

        yyjson_mut_val *blocks = yyjson_mut_arr(doc);
        yyjson_mut_obj_add_val(doc, to, "blocks", blocks);
        for (int bi = 0; bi < tr->block_count; ++bi) {
            const mcode_block *b = &tr->blocks[bi];
            yyjson_mut_val *bo = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_int(doc, bo, "kind", (int)b->kind);
            yyjson_mut_obj_add_strcpy(doc, bo, "text", mcode_str_cstr(&b->text));
            if (b->kind == MCODE_BLOCK_REASONING) {
                yyjson_mut_obj_add_bool(doc, bo, "thinking", b->thinking);
            } else if (b->kind == MCODE_BLOCK_TOOL) {
                yyjson_mut_obj_add_strcpy(doc, bo, "tool_id", b->tool_id);
                yyjson_mut_obj_add_strcpy(doc, bo, "tool_name", b->tool_name);
                yyjson_mut_obj_add_strcpy(doc, bo, "tool_detail", b->tool_detail);
                yyjson_mut_obj_add_strcpy(doc, bo, "input", mcode_str_cstr(&b->input));
                yyjson_mut_obj_add_strcpy(doc, bo, "output", mcode_str_cstr(&b->output));
                yyjson_mut_obj_add_int(doc, bo, "status", (int)b->status);
            } else if (b->kind == MCODE_BLOCK_NOTICE) {
                yyjson_mut_obj_add_int(doc, bo, "notice_tone", (int)b->notice_tone);
            }
            yyjson_mut_obj_add_real(doc, bo, "duration_sec", (double)b->duration_sec);
            yyjson_mut_arr_append(blocks, bo);
        }
        yyjson_mut_arr_append(turns_arr, to);
    }

    if (t->pending_approval.active) {
        const mcode_pending_approval *pa = &t->pending_approval;
        yyjson_mut_val *ao = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, ao, "title", pa->title);
        yyjson_mut_obj_add_strcpy(doc, ao, "tool_name", pa->tool_name);
        yyjson_mut_obj_add_strcpy(doc, ao, "command", pa->command);
        yyjson_mut_obj_add_strcpy(doc, ao, "reason", pa->reason);
        yyjson_mut_obj_add_strcpy(doc, ao, "details", pa->details);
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
            yyjson_mut_obj_add_strcpy(doc, io, "id", it->id);
            yyjson_mut_obj_add_strcpy(doc, io, "other_id", it->other_id);
            yyjson_mut_obj_add_strcpy(doc, io, "header", it->header);
            yyjson_mut_obj_add_strcpy(doc, io, "question", it->question);
            yyjson_mut_obj_add_bool(doc, io, "multi_select", it->multi_select);
            yyjson_mut_obj_add_bool(doc, io, "allow_other", it->allow_other);
            yyjson_mut_obj_add_bool(doc, io, "is_secret", it->is_secret);
            yyjson_mut_obj_add_int(doc, io, "value_kind", (int)it->value_kind);
            yyjson_mut_val *opts = yyjson_mut_arr(doc);
            yyjson_mut_obj_add_val(doc, io, "options", opts);
            for (int oi = 0; oi < it->option_count && oi < MCODE_MAX_QUESTION_OPTIONS; ++oi) {
                yyjson_mut_val *oo = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, oo, "label", it->options[oi].label);
                yyjson_mut_obj_add_strcpy(doc, oo, "value", it->options[oi].value);
                yyjson_mut_obj_add_strcpy(doc, oo, "description", it->options[oi].description);
                yyjson_mut_arr_append(opts, oo);
            }
            yyjson_mut_arr_append(items, io);
        }
        yyjson_mut_obj_add_val(doc, o, "pending_question", qo);
    }

    return o;
}

yyjson_mut_val *mcode_remote_json_question_answers(yyjson_mut_doc *doc,
                                                   const mcode_pending_question *pq) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    if (!arr || !pq) return arr;
    for (int i = 0; i < pq->count && i < MCODE_MAX_QUESTIONS; ++i) {
        yyjson_mut_val *ao = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, ao, "id", pq->items[i].id);
        yyjson_mut_obj_add_uint(doc, ao, "selected_mask", pq->items[i].selected_mask);
        yyjson_mut_obj_add_strcpy(doc, ao, "other_text", pq->items[i].other_text);
        yyjson_mut_arr_append(arr, ao);
    }
    return arr;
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
    dst->is_git_repo = jbool(obj, "is_git_repo", false);
    dst->open_cursor_exhausted = true;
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
    snprintf(dst->status_text, sizeof dst->status_text, "%s", jstr(obj, "status_text", ""));
    dst->is_draft = false;
    dst->in_db = false;
}

void mcode_remote_apply_thread_full(mcode_thread *dst, yyjson_val *obj,
                                    const char *worker_id, const char *worker_name) {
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

    dst->turns_loaded = true;
    dst->stored_turn_count = dst->turn_count;
    dst->remote_hydrated = true;
    dst->remote_hydrating = false;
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
