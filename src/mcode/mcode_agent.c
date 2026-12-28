#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_agent.h"
#include "mcode_files.h"
#include "mcode_git.h"
#include "mcode_proc.h"
#include "mcode_thread.h"
#include "app_log.h"
#include <yyjson.h>

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef _WIN32
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <direct.h>
#include <sys/stat.h>
#endif

typedef enum {
    EV_SESSION = 0,
    EV_TURN_ID,
    EV_SESSION_REVERTED,
    EV_TEXT_DELTA,
    EV_REASONING_DELTA,
    EV_REASONING_DONE,
    EV_TOOL_START,
    EV_TOOL_INPUT_DELTA,
    EV_TOOL_OUTPUT_DELTA,
    EV_TOOL_RESULT,
    EV_IMAGE,
    EV_PLAN_UPDATE,
    EV_PLAN_DELTA,
    EV_PLAN_SET,
    EV_NOTICE,
    EV_APPROVAL_REQUEST,
    EV_APPROVAL_CLEAR,
    EV_QUESTION_REQUEST,
    EV_QUESTION_CLEAR,
    EV_STATUS,
    EV_USAGE,
    EV_RATE_LIMIT,
    EV_PROVIDER_COMMANDS,
    EV_STEER_REJECTED,
    EV_ERROR,
    EV_DONE,
} agent_ev_kind;

typedef enum {
    AGENT_PROTO_CLAUDE_CTL = 0,
    AGENT_PROTO_CODEX_RPC,
    AGENT_PROTO_AGY_ACP,
} agent_proto_kind;

typedef enum {
    APPROVAL_KIND_NONE = 0,
    APPROVAL_KIND_AGY_ACP,
    APPROVAL_KIND_CLAUDE_TOOL,
    APPROVAL_KIND_CODEX_CMD,
    APPROVAL_KIND_CODEX_FILE,
    APPROVAL_KIND_CODEX_PERMS,
    APPROVAL_KIND_CODEX_LEGACY,
    APPROVAL_KIND_CODEX_ELICIT,
} approval_rpc_kind;

typedef enum {
    QUESTION_KIND_NONE = 0,
    QUESTION_KIND_CODEX,
    QUESTION_KIND_CLAUDE,
    QUESTION_KIND_AGY,
    QUESTION_KIND_AGY_ELICIT,
} question_rpc_kind;

typedef struct agent_ev {
    agent_ev_kind kind;
    char *text;
    char *tool_id;
    char *tool_name;
    char *tool_detail;
    char *extra_a; /* approval reason / image path */
    char *extra_b; /* approval raw details */
    bool flag; /* failed / killed / can_allow_session / replace_usage */
    bool flag_b; /* steer_interrupted */
    int int_a; /* exit_code / notice_tone / plan_step_count */
    int64_t tok_in;
    int64_t tok_out;
    int64_t tok_cached;
    int64_t tok_ctx;
    int64_t tok_ctx_win;
    double dbl_a; /* cost_usd */
    mcode_provider_quota *quota; /* non-NULL only for EV_RATE_LIMIT */
    mcode_plan_step *plan_steps; /* non-NULL only for EV_PLAN_UPDATE */
    mcode_pending_question *question; /* non-NULL only for EV_QUESTION_REQUEST */
    mcode_provider_cmd *provider_cmds; /* non-NULL only for EV_PROVIDER_COMMANDS (count in int_a) */
    mcode_image_list images; /* non-empty only for EV_STEER_REJECTED with attachments */
    struct agent_ev *next;
} agent_ev;

typedef struct agent_steer_payload {
    char *text;
    char *raw_text; /* original user text (e.g. with /skill prefix) for rejection fallback */
    char skill_name[MCODE_CMD_NAME_MAX];
    char skill_path[MCODE_PATH_MAX];
    mcode_image_list images;
} agent_steer_payload;

typedef struct claude_live_steer {
    char uuid[40];
    char *text;
    mcode_image_list images;
    bool started;
    bool completed;
} claude_live_steer;

typedef struct run_write_item {
    char *data;
    size_t len;
    struct run_write_item *next;
} run_write_item;

typedef enum {
    CODEX_ACT_TURN = 0,
    CODEX_ACT_REVIEW,
    CODEX_ACT_COMPACT,
    CODEX_ACT_GOAL_GET,
    CODEX_ACT_GOAL_SET,
    CODEX_ACT_GOAL_CLEAR,
    CODEX_ACT_SHELL,
    CODEX_ACT_MCP_LIST,
} codex_rpc_action;

struct mcode_agent_run {
    app_agent_kind agent;
    agent_proto_kind proto;
    mcode_proc *proc;

    /* Bidirectional RPC handshake / turn state */
    codex_rpc_action codex_action;
    char *codex_action_arg;
    bool codex_emitted_compacted;
    char *init_prompt;
    char *fallback_prompt;
    char init_skill_name[MCODE_CMD_NAME_MAX];
    char init_skill_path[MCODE_PATH_MAX];
    mcode_image_list init_images;
    char init_cwd[MCODE_PATH_MAX];
    char init_mcp_path[MCODE_PATH_MAX];
    char init_model[APP_MODEL_NAME_MAX];
    char resolved_model[APP_MODEL_NAME_MAX];
    char init_effort[32];
    mcode_speed_mode init_speed;
    mcode_permission_mode init_perm_mode;
    char init_session_id[MCODE_SESSION_MAX];
    bool init_fork_session;
    char init_fork_last_turn_id[128];
    char init_revert_before_turn_id[128];
    char active_session_id[MCODE_SESSION_MAX];
    char active_turn_id[128];
    int next_rpc_id;
    bool rpc_prompt_sent;
    bool rpc_turn_done;
    bool stop_requested;
    bool steer_interrupting;
    double interrupt_requested_at;
    bool has_emitted_text;
    bool need_text_sep;
    int64_t codex_turn_in_tokens;
    int64_t codex_turn_out_tokens;
    int64_t codex_turn_cached_tokens;
    int64_t codex_last_ctx_tokens;
    int64_t codex_ctx_window;
    bool codex_emitted_live_usage;
    int64_t claude_last_ctx_tokens;
    bool claude_pass_had_text;
    bool claude_seen_replay_support;
    double claude_waiting_steer_at;
    claude_live_steer *claude_steers;
    int claude_steer_count;
    int claude_steer_cap;

    /* Codex & Antigravity ACP live-steer tracking (protected by mu) */
    agent_steer_payload *pending_live_steers;
    int pending_live_steer_count;
    int pending_live_steer_cap;
    int64_t inflight_steer_ids[16];
    agent_steer_payload inflight_steers[16];
    int inflight_steer_count;
    int64_t agy_open_prompts[16];
    int agy_open_prompt_count;

    /* Pending approval RPC FIFO queue (protected by mu) */
    struct pending_approval_item *approval_head;
    struct pending_approval_item *approval_tail;

    /* Pending interactive question RPC metadata (protected by mu) */
    bool question_pending;
    question_rpc_kind question_kind;
    bool question_rpc_id_is_str;
    char question_rpc_id_str[128];
    int64_t question_rpc_id_num;
    char *question_payload_json;

    /* Background line assembly */
    mcode_str out_line;
    mcode_str err_line;
    mcode_str stderr_tail;
    bool streamed_text_deltas;
    bool streamed_thinking_deltas;
    char active_tool_id[128];

    /* Lazy background stdin writer for large JSON-RPC payloads (protected by mu) */
    mcode_cond write_cond;
    mcode_thread_handle writer_thread;
    bool writer_started;
    bool writer_stop;
    run_write_item *write_head;
    run_write_item *write_tail;

    /* Optional background pre-turn Git checkpoint + subprocess launch (protected by mu) */
    mcode_thread_handle launch_thread;
    bool launch_started;
    bool launch_pending;
    bool launch_cancel;
    bool launch_capture_ckpt;
    char **launch_argv;
    char **launch_env;
    char *launch_bin;
    char captured_ckpt[65];
    bool has_captured_ckpt;

    /* Thread-safe event queue */
    mcode_mutex mu;
    agent_ev *head;
    agent_ev *tail;
    bool finished;
};

static void ev_free(agent_ev *ev) {
    if (!ev) return;
    free(ev->text);
    free(ev->tool_id);
    free(ev->tool_name);
    free(ev->tool_detail);
    free(ev->extra_a);
    free(ev->extra_b);
    free(ev->quota);
    free(ev->plan_steps);
    free(ev->question);
    free(ev->provider_cmds);
    mcode_image_list_free(&ev->images);
    free(ev);
}

static void steer_payload_free(agent_steer_payload *p) {
    if (!p) return;
    free(p->text);
    p->text = NULL;
    free(p->raw_text);
    p->raw_text = NULL;
    mcode_image_list_free(&p->images);
}

static const char *steer_payload_fallback_text(const agent_steer_payload *p) {
    if (!p) return "";
    if (p->raw_text && p->raw_text[0]) return p->raw_text;
    return p->text ? p->text : "";
}

static char *dup_or_null(const char *s) {
    return s ? strdup(s) : NULL;
}

static char *dup_slice(const char *s, size_t len) {
    char *out = malloc(len + 1);
    if (!out) return NULL;
    if (len > 0) memcpy(out, s, len);
    out[len] = '\0';
    return out;
}

static void push_ev(mcode_agent_run *run, agent_ev *ev) {
    if (!run || !ev) { ev_free(ev); return; }
    ev->next = NULL;
    mcode_mutex_lock(&run->mu);
    if (run->tail) run->tail->next = ev;
    else run->head = ev;
    run->tail = ev;
    mcode_mutex_unlock(&run->mu);
}

static void emit_simple(mcode_agent_run *run, agent_ev_kind kind, const char *text) {
    agent_ev *ev = calloc(1, sizeof *ev);
    if (!ev) return;
    ev->kind = kind;
    ev->text = dup_or_null(text);
    push_ev(run, ev);
}

static void emit_steer_rejected(mcode_agent_run *run, const char *text,
                                const mcode_image_list *images) {
    bool has_text = (text && text[0]);
    bool has_imgs = (images && images->count > 0);
    if (!run || (!has_text && !has_imgs)) return;
    agent_ev *ev = calloc(1, sizeof *ev);
    if (!ev) return;
    ev->kind = EV_STEER_REJECTED;
    ev->text = dup_or_null(text ? text : "");
    if (has_imgs) {
        mcode_image_list_copy(&ev->images, images);
    }
    push_ev(run, ev);
}

static void emit_tool_start(mcode_agent_run *run, const char *id, const char *name,
                            const char *detail, const char *input) {
    agent_ev *ev = calloc(1, sizeof *ev);
    if (!ev) return;
    ev->kind = EV_TOOL_START;
    ev->tool_id = dup_or_null(id);
    ev->tool_name = dup_or_null(name);
    ev->tool_detail = dup_or_null(detail);
    ev->text = dup_or_null(input);
    push_ev(run, ev);
}

static void emit_tool_result_code(mcode_agent_run *run, const char *id, const char *output,
                                  bool failed, int exit_code) {
    agent_ev *ev = calloc(1, sizeof *ev);
    if (!ev) return;
    ev->kind = EV_TOOL_RESULT;
    ev->tool_id = dup_or_null(id);
    ev->text = dup_or_null(output);
    ev->flag = failed;
    ev->int_a = exit_code;
    push_ev(run, ev);
}

static void emit_tool_result(mcode_agent_run *run, const char *id, const char *output, bool failed) {
    emit_tool_result_code(run, id, output, failed, -1);
}

static void emit_image_ev(mcode_agent_run *run, const char *image_path, const char *caption) {
    if (!run || !image_path || !image_path[0]) return;
    emit_simple(run, EV_REASONING_DONE, NULL);
    agent_ev *ev = calloc(1, sizeof *ev);
    if (!ev) return;
    ev->kind = EV_IMAGE;
    ev->extra_a = dup_or_null(image_path);
    ev->text = dup_or_null(caption ? caption : "");
    push_ev(run, ev);
}

static bool file_exists_nonempty(const char *path) {
    if (!path || !path[0]) return false;
    struct stat st;
    return stat(path, &st) == 0 && st.st_size > 0;
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
    if (c >= '0' && c <= '9') return 52 + (c - '0');
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static unsigned char *decode_base64_bytes(const char *src, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!src || !src[0]) return NULL;
    if (strncmp(src, "data:", 5) == 0) {
        const char *comma = strchr(src, ',');
        if (!comma) return NULL;
        src = comma + 1;
    }
    size_t slen = strlen(src);
    if (slen < 4) return NULL;
    size_t max_out = (slen / 4) * 3 + 4;
    unsigned char *out = malloc(max_out);
    if (!out) return NULL;

    size_t w = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < slen; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == '=') break;
        if (isspace(c)) continue;
        int v = b64_val(c);
        if (v < 0) continue;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[w++] = (unsigned char)((acc >> bits) & 0xFFu);
        }
    }
    if (w == 0) {
        free(out);
        return NULL;
    }
    if (out_len) *out_len = w;
    return out;
}

static bool save_base64_image_to_disk(const char *raw_b64, const char *mime_hint,
                                      const char *id_hint, char *out_path, size_t out_cap) {
    if (out_path && out_cap > 0) out_path[0] = '\0';
    if (!raw_b64 || !raw_b64[0] || !out_path || out_cap == 0) return false;

    size_t nbytes = 0;
    unsigned char *bytes = decode_base64_bytes(raw_b64, &nbytes);
    if (!bytes || nbytes < 8) {
        free(bytes);
        return false;
    }

    const char *ext = NULL;
    if (bytes[0] == 0x89 && bytes[1] == 0x50 && bytes[2] == 0x4E && bytes[3] == 0x47) {
        ext = "png";
    } else if (bytes[0] == 0xFF && bytes[1] == 0xD8 && bytes[2] == 0xFF) {
        ext = "jpg";
    } else if (nbytes >= 12 && memcmp(bytes, "RIFF", 4) == 0 && memcmp(bytes + 8, "WEBP", 4) == 0) {
        ext = "webp";
    } else if (nbytes >= 6 && (memcmp(bytes, "GIF87a", 6) == 0 || memcmp(bytes, "GIF89a", 6) == 0)) {
        ext = "gif";
    } else if (mime_hint && (strstr(mime_hint, "png") || strstr(mime_hint, "PNG"))) {
        ext = "png";
    } else if (mime_hint && (strstr(mime_hint, "jpeg") || strstr(mime_hint, "jpg") ||
                             strstr(mime_hint, "JPEG") || strstr(mime_hint, "JPG"))) {
        ext = "jpg";
    } else if (mime_hint && (strstr(mime_hint, "webp") || strstr(mime_hint, "WEBP"))) {
        ext = "webp";
    } else if (mime_hint && (strstr(mime_hint, "gif") || strstr(mime_hint, "GIF"))) {
        ext = "gif";
    }
    if (!ext) {
        free(bytes);
        return false;
    }

    char base_dir[MCODE_PATH_MAX] = "";
    char img_dir[MCODE_PATH_MAX] = "";
    if (app_settings_dir(base_dir, sizeof base_dir, NULL, true) && base_dir[0]) {
        snprintf(img_dir, sizeof img_dir, "%s/generated_images", base_dir);
    } else {
        const char *tmp = getenv("TMPDIR");
        if (!tmp || !tmp[0]) tmp = "/tmp";
        snprintf(img_dir, sizeof img_dir, "%s/mcode-images", tmp);
    }
#ifdef _WIN32
    (void)_mkdir(img_dir);
#else
    (void)mkdir(img_dir, 0700);
#endif

    char safe_id[64] = "";
    if (id_hint && id_hint[0]) {
        size_t w = 0;
        for (const char *p = id_hint; *p && w + 1 < sizeof safe_id; ++p) {
            unsigned char c = (unsigned char)*p;
            if (isalnum(c) || c == '-' || c == '_') safe_id[w++] = (char)c;
        }
        safe_id[w] = '\0';
    }
    if (!safe_id[0]) snprintf(safe_id, sizeof safe_id, "img");

    /* Always append a unique per-image suffix so parallel agents/turns never clobber each other. */
#ifdef _WIN32
    static volatile long g_img_seq = 0;
    unsigned long seq = (unsigned long)InterlockedIncrement(&g_img_seq);
#else
    static unsigned long g_img_seq = 0;
    unsigned long seq = __sync_add_and_fetch(&g_img_seq, 1UL);
#endif
    int pn = snprintf(out_path, out_cap, "%s/%s_%llx_%lu.%s",
                      img_dir, safe_id, (unsigned long long)mcode_now_epoch(), seq, ext);
    if (pn <= 0 || (size_t)pn >= out_cap) {
        out_path[0] = '\0';
        free(bytes);
        return false;
    }

    FILE *f = fopen(out_path, "wb");
    if (!f) {
        out_path[0] = '\0';
        free(bytes);
        return false;
    }
    bool ok = (fwrite(bytes, 1, nbytes, f) == nbytes);
    if (fclose(f) != 0) ok = false;
    free(bytes);
    if (!ok) {
        remove(out_path);
        out_path[0] = '\0';
        return false;
    }
    return true;
}

static const char *jstr(yyjson_val *obj, const char *key);

static bool emit_json_image_content(mcode_agent_run *run, yyjson_val *item, const char *id_hint) {
    if (!run || !yyjson_is_obj(item)) return false;
    const char *t = jstr(item, "type");
    if (!t || strcmp(t, "image") != 0) return false;

    const char *path = jstr(item, "path");
    if (!path) path = jstr(item, "savedPath");
    if (!path) path = jstr(item, "uri");
    if (!path) path = jstr(item, "url");
    if (path && (strncmp(path, "http://", 7) == 0 || strncmp(path, "https://", 8) == 0)) {
        emit_image_ev(run, path, "");
        return true;
    }
    if (path && strncmp(path, "file://", 7) == 0) path += 7;
    if (path && file_exists_nonempty(path)) {
        emit_image_ev(run, path, "");
        return true;
    }

    const char *b64 = jstr(item, "data");
    const char *mime = jstr(item, "mimeType");
    if (!mime) mime = jstr(item, "media_type");
    yyjson_val *src = yyjson_obj_get(item, "source");
    if (yyjson_is_obj(src)) {
        if (!b64) b64 = jstr(src, "data");
        if (!mime) mime = jstr(src, "media_type");
        if (!mime) mime = jstr(src, "mimeType");
    }
    if (b64 && b64[0]) {
        char saved[MCODE_PATH_MAX] = "";
        if (save_base64_image_to_disk(b64, mime, id_hint, saved, sizeof saved)) {
            emit_image_ev(run, saved, "");
            return true;
        }
    }
    return false;
}

static void emit_tool_output_delta(mcode_agent_run *run, const char *id, const char *delta) {
    if (!run || !id || !id[0] || !delta || !delta[0]) return;
    agent_ev *ev = calloc(1, sizeof *ev);
    if (!ev) return;
    ev->kind = EV_TOOL_OUTPUT_DELTA;
    ev->tool_id = dup_or_null(id);
    ev->text = dup_or_null(delta);
    push_ev(run, ev);
}

static void emit_notice_ev(mcode_agent_run *run, const char *text, cui_tone tone) {
    if (!run || !text || !text[0]) return;
    agent_ev *ev = calloc(1, sizeof *ev);
    if (!ev) return;
    ev->kind = EV_NOTICE;
    ev->text = dup_or_null(text);
    ev->int_a = (int)tone;
    push_ev(run, ev);
}

static void emit_plan_update_ev(mcode_agent_run *run, const char *title,
                                const mcode_plan_step *steps, int count) {
    if (!run) return;
    if (count < 0) count = 0;
    if (count > MCODE_MAX_PLAN_STEPS) count = MCODE_MAX_PLAN_STEPS;
    agent_ev *ev = calloc(1, sizeof *ev);
    if (!ev) return;
    ev->kind = EV_PLAN_UPDATE;
    ev->text = dup_or_null(title ? title : "");
    ev->int_a = count;
    if (count > 0 && steps) {
        ev->plan_steps = calloc((size_t)count, sizeof *ev->plan_steps);
        if (!ev->plan_steps) {
            ev_free(ev);
            return;
        }
        memcpy(ev->plan_steps, steps, (size_t)count * sizeof *ev->plan_steps);
    }
    push_ev(run, ev);
}

static void emit_question_request_ev(mcode_agent_run *run, const mcode_pending_question *q) {
    if (!run || !q || q->count <= 0) return;
    agent_ev *ev = calloc(1, sizeof *ev);
    if (!ev) return;
    ev->kind = EV_QUESTION_REQUEST;
    ev->question = calloc(1, sizeof *ev->question);
    if (!ev->question) {
        ev_free(ev);
        return;
    }
    *ev->question = *q;
    ev->question->active = true;
    push_ev(run, ev);
    emit_simple(run, EV_STATUS, "Waiting for answer...");
}

static cui_task_status parse_plan_step_status(const char *s) {
    if (!s || !s[0]) return CUI_TASK_PENDING;
    if (strcmp(s, "completed") == 0 || strcmp(s, "done") == 0) return CUI_TASK_DONE;
    if (strcmp(s, "inProgress") == 0 || strcmp(s, "in_progress") == 0 ||
        strcmp(s, "running") == 0) return CUI_TASK_RUNNING;
    if (strcmp(s, "failed") == 0 || strcmp(s, "error") == 0) return CUI_TASK_FAILED;
    if (strcmp(s, "skipped") == 0 || strcmp(s, "cancelled") == 0 ||
        strcmp(s, "canceled") == 0) return CUI_TASK_SKIPPED;
    return CUI_TASK_PENDING;
}

static bool parse_questions_array(yyjson_val *q_arr, bool is_claude, mcode_pending_question *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!yyjson_is_arr(q_arr)) return false;

    size_t idx, max;
    yyjson_val *qv;
    yyjson_arr_foreach(q_arr, idx, max, qv) {
        if (out->count >= MCODE_MAX_QUESTIONS || !yyjson_is_obj(qv)) continue;
        const char *qtext = jstr(qv, "question");
        if (!qtext || !qtext[0]) continue;
        mcode_question_item *qi = &out->items[out->count];
        const char *qid = jstr(qv, "id");
        const char *hdr = jstr(qv, "header");
        snprintf(qi->id, sizeof qi->id, "%s", (qid && qid[0]) ? qid : qtext);
        snprintf(qi->header, sizeof qi->header, "%s", (hdr && hdr[0]) ? hdr : "Question");
        snprintf(qi->question, sizeof qi->question, "%s", qtext);

        yyjson_val *ms = yyjson_obj_get(qv, "multiSelect");
        if (!ms) ms = yyjson_obj_get(qv, "multi_select");
        qi->multi_select = yyjson_is_bool(ms) && yyjson_get_bool(ms);

        yyjson_val *io = yyjson_obj_get(qv, "isOther");
        qi->allow_other = is_claude ? true : (yyjson_is_bool(io) && yyjson_get_bool(io));

        yyjson_val *isec = yyjson_obj_get(qv, "isSecret");
        qi->is_secret = yyjson_is_bool(isec) && yyjson_get_bool(isec);

        yyjson_val *opts = yyjson_obj_get(qv, "options");
        if (yyjson_is_arr(opts)) {
            size_t oi, omax;
            yyjson_val *ov;
            yyjson_arr_foreach(opts, oi, omax, ov) {
                if (qi->option_count >= MCODE_MAX_QUESTION_OPTIONS || !yyjson_is_obj(ov)) continue;
                const char *lbl = jstr(ov, "label");
                if (!lbl || !lbl[0]) continue;
                const char *desc = jstr(ov, "description");
                snprintf(qi->options[qi->option_count].label,
                         sizeof qi->options[qi->option_count].label, "%s", lbl);
                if (desc && desc[0]) {
                    snprintf(qi->options[qi->option_count].description,
                             sizeof qi->options[qi->option_count].description, "%s", desc);
                }
                qi->option_count++;
            }
        }
        if (qi->option_count == 0) {
            qi->allow_other = true;
        }
        out->count++;
    }
    out->active = (out->count > 0);
    return out->active;
}

/* Parse Codex `request_user_input_async` questions attached to an `agentMessage` item. */
static bool parse_async_questions_array(yyjson_val *q_arr, mcode_pending_question *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!yyjson_is_arr(q_arr)) return false;

    size_t idx, max;
    yyjson_val *qv;
    yyjson_arr_foreach(q_arr, idx, max, qv) {
        if (out->count >= MCODE_MAX_QUESTIONS || !yyjson_is_obj(qv)) continue;
        const char *title = jstr(qv, "title");
        if (!title || !title[0]) title = jstr(qv, "question");
        if (!title || !title[0]) continue;

        mcode_question_item *qi = &out->items[out->count];
        snprintf(qi->id, sizeof qi->id, "q%d", out->count + 1);
        snprintf(qi->question, sizeof qi->question, "%s", title);
        qi->allow_other = true;

        yyjson_val *opts = yyjson_obj_get(qv, "options");
        if (yyjson_is_arr(opts)) {
            size_t oi, omax;
            yyjson_val *ov;
            yyjson_arr_foreach(opts, oi, omax, ov) {
                if (qi->option_count >= MCODE_MAX_QUESTION_OPTIONS) break;
                const char *lbl = yyjson_is_str(ov) ? yyjson_get_str(ov)
                                                    : (yyjson_is_obj(ov) ? jstr(ov, "label") : NULL);
                if (!lbl || !lbl[0]) continue;
                snprintf(qi->options[qi->option_count].label,
                         sizeof qi->options[qi->option_count].label, "%s", lbl);
                qi->option_count++;
            }
        }
        /* Codex async question spec: first option is preselected (never auto-submitted). */
        if (qi->option_count > 0) {
            qi->selected_mask = 1u;
        }
        out->count++;
    }
    out->active = (out->count > 0);
    out->is_async = out->active;
    return out->active;
}

static void schema_val_to_str(yyjson_val *v, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!v) return;
    if (yyjson_is_str(v)) {
        snprintf(out, cap, "%s", yyjson_get_str(v));
    } else if (yyjson_is_sint(v)) {
        snprintf(out, cap, "%lld", (long long)yyjson_get_sint(v));
    } else if (yyjson_is_uint(v)) {
        snprintf(out, cap, "%llu", (unsigned long long)yyjson_get_uint(v));
    } else if (yyjson_is_real(v)) {
        snprintf(out, cap, "%g", yyjson_get_real(v));
    } else if (yyjson_is_bool(v)) {
        snprintf(out, cap, "%s", yyjson_get_bool(v) ? "true" : "false");
    }
}

static void add_schema_const_options(yyjson_val *arr, mcode_question_item *qi) {
    if (!yyjson_is_arr(arr) || !qi) return;
    size_t i, max;
    yyjson_val *ov;
    yyjson_arr_foreach(arr, i, max, ov) {
        if (qi->option_count >= MCODE_MAX_QUESTION_OPTIONS || !yyjson_is_obj(ov)) continue;
        char cval[128] = "";
        schema_val_to_str(yyjson_obj_get(ov, "const"), cval, sizeof cval);
        const char *lbl = jstr(ov, "title");
        if (!lbl || !lbl[0]) lbl = jstr(ov, "label");
        if ((!lbl || !lbl[0]) && cval[0]) lbl = cval;
        if (!lbl || !lbl[0]) continue;
        const char *desc = jstr(ov, "description");
        mcode_question_option *qo = &qi->options[qi->option_count++];
        snprintf(qo->label, sizeof qo->label, "%s", lbl);
        snprintf(qo->value, sizeof qo->value, "%s", cval[0] ? cval : lbl);
        if (desc && desc[0]) {
            snprintf(qo->description, sizeof qo->description, "%s", desc);
        }
    }
}

static void add_schema_enum_options(yyjson_val *enum_arr, yyjson_val *names_arr,
                                    mcode_question_item *qi) {
    if (!yyjson_is_arr(enum_arr) || !qi) return;
    size_t i, max;
    yyjson_val *ev;
    yyjson_arr_foreach(enum_arr, i, max, ev) {
        if (qi->option_count >= MCODE_MAX_QUESTION_OPTIONS) break;
        char cval[128] = "";
        schema_val_to_str(ev, cval, sizeof cval);
        if (!cval[0]) continue;
        yyjson_val *nv = yyjson_is_arr(names_arr) ? yyjson_arr_get(names_arr, i) : NULL;
        const char *lbl = (nv && yyjson_is_str(nv) && yyjson_get_str(nv)[0])
            ? yyjson_get_str(nv) : cval;
        mcode_question_option *qo = &qi->options[qi->option_count++];
        snprintf(qo->label, sizeof qo->label, "%s", lbl);
        snprintf(qo->value, sizeof qo->value, "%s", cval);
    }
}

/* Parse ACP `elicitation/create` (mode: "form") JSON Schema properties into question items. */
static bool parse_acp_elicitation_schema(yyjson_val *params, mcode_pending_question *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!yyjson_is_obj(params)) return false;

    yyjson_val *schema = yyjson_obj_get(params, "requestedSchema");
    yyjson_val *props = yyjson_is_obj(schema) ? yyjson_obj_get(schema, "properties") : NULL;
    if (!yyjson_is_obj(props)) return false;

    size_t prop_count = yyjson_obj_size(props);
    const char *top_msg = jstr(params, "message");
    size_t idx, max;
    yyjson_val *key_v, *prop_v;
    yyjson_obj_foreach(props, idx, max, key_v, prop_v) {
        const char *key = yyjson_is_str(key_v) ? yyjson_get_str(key_v) : NULL;
        if (!key || !key[0] || !yyjson_is_obj(prop_v)) continue;

        const char *ptype = jstr(prop_v, "type");
        bool is_plain_str = (!ptype || !ptype[0] || strcmp(ptype, "string") == 0) &&
                            !yyjson_obj_get(prop_v, "oneOf") &&
                            !yyjson_obj_get(prop_v, "anyOf") &&
                            !yyjson_obj_get(prop_v, "enum");
        size_t klen = strlen(key);
        if (is_plain_str && klen > 6 && strcmp(key + klen - 6, "_other") == 0) {
            size_t base_len = klen - 6;
            bool attached = false;
            for (int k = 0; k < out->count; ++k) {
                if (!out->items[k].other_id[0] &&
                    strlen(out->items[k].id) == base_len &&
                    strncmp(out->items[k].id, key, base_len) == 0) {
                    snprintf(out->items[k].other_id, sizeof out->items[k].other_id, "%s", key);
                    out->items[k].allow_other = true;
                    attached = true;
                    break;
                }
            }
            if (attached) continue;
        }

        if (out->count >= MCODE_MAX_QUESTIONS) continue;
        mcode_question_item *qi = &out->items[out->count];
        snprintf(qi->id, sizeof qi->id, "%s", key);

        const char *qtitle = jstr(prop_v, "title");
        const char *qdesc = jstr(prop_v, "description");
        const char *qtxt = (qtitle && qtitle[0]) ? qtitle
                         : ((qdesc && qdesc[0]) ? qdesc
                         : ((prop_count == 1 && top_msg && top_msg[0]) ? top_msg : key));
        snprintf(qi->question, sizeof qi->question, "%s", qtxt);

        if (ptype && strcmp(ptype, "array") == 0) {
            qi->multi_select = true;
            yyjson_val *items = yyjson_obj_get(prop_v, "items");
            if (yyjson_is_obj(items)) {
                yyjson_val *any_of = yyjson_obj_get(items, "anyOf");
                if (!any_of) any_of = yyjson_obj_get(items, "oneOf");
                if (yyjson_is_arr(any_of)) {
                    add_schema_const_options(any_of, qi);
                } else {
                    add_schema_enum_options(yyjson_obj_get(items, "enum"),
                                            yyjson_obj_get(items, "enumNames"), qi);
                }
            }
            if (qi->option_count == 0) qi->allow_other = true;
        } else if (ptype && strcmp(ptype, "boolean") == 0) {
            qi->value_kind = MCODE_QVAL_BOOL;
            snprintf(qi->options[0].label, sizeof qi->options[0].label, "Yes");
            snprintf(qi->options[0].value, sizeof qi->options[0].value, "true");
            snprintf(qi->options[1].label, sizeof qi->options[1].label, "No");
            snprintf(qi->options[1].value, sizeof qi->options[1].value, "false");
            qi->option_count = 2;
            qi->allow_other = false;
        } else if (ptype && (strcmp(ptype, "integer") == 0 || strcmp(ptype, "number") == 0)) {
            qi->value_kind = (strcmp(ptype, "integer") == 0) ? MCODE_QVAL_INT : MCODE_QVAL_NUMBER;
            qi->allow_other = true;
        } else {
            yyjson_val *one_of = yyjson_obj_get(prop_v, "oneOf");
            if (!one_of) one_of = yyjson_obj_get(prop_v, "anyOf");
            if (yyjson_is_arr(one_of)) {
                add_schema_const_options(one_of, qi);
            } else {
                add_schema_enum_options(yyjson_obj_get(prop_v, "enum"),
                                        yyjson_obj_get(prop_v, "enumNames"), qi);
            }
            if (qi->option_count == 0) qi->allow_other = true;
            const char *fmt = jstr(prop_v, "format");
            if (fmt && strcmp(fmt, "password") == 0) qi->is_secret = true;
        }
        out->count++;
    }
    out->active = (out->count > 0);
    return out->active;
}

/* ---- Multimodal local image extraction & base64 encoding for prompt inputs ---- */
enum {
    MCODE_PROMPT_IMAGE_MAX_BYTES = 15 * 1024 * 1024,
};

static bool ag_starts_with_icase(const char *s, const char *prefix) {
    while (*prefix) {
        if (!*s || tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return false;
        ++s;
        ++prefix;
    }
    return true;
}

static int ag_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static bool ag_has_image_ext(const char *path) {
    if (!path || !path[0]) return false;
    size_t len = 0;
    while (path[len] && path[len] != '?' && path[len] != '#') ++len;
    while (len > 0 && isspace((unsigned char)path[len - 1])) --len;
    if (len < 4) return false;
    const char *dot = NULL;
    for (size_t i = len; i > 0; --i) {
        if (path[i - 1] == '/' || path[i - 1] == '\\') break;
        if (path[i - 1] == '.') { dot = path + (i - 1); break; }
    }
    if (!dot) return false;
    size_t elen = (size_t)((path + len) - (dot + 1));
    if (elen == 3) {
        return ag_starts_with_icase(dot + 1, "png") ||
               ag_starts_with_icase(dot + 1, "jpg") ||
               ag_starts_with_icase(dot + 1, "gif");
    }
    if (elen == 4) {
        return ag_starts_with_icase(dot + 1, "jpeg") ||
               ag_starts_with_icase(dot + 1, "webp");
    }
    return false;
}

static bool ag_probe_image_file(const char *path, const char **out_mime) {
    if (out_mime) *out_mime = NULL;
    if (!path || !path[0]) return false;
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 8 || st.st_size > MCODE_PROMPT_IMAGE_MAX_BYTES) {
        return false;
    }
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    unsigned char hdr[12] = { 0 };
    size_t nr = fread(hdr, 1, sizeof hdr, f);
    fclose(f);
    if (nr < 4) return false;
    if (hdr[0] == 0x89 && hdr[1] == 0x50 && hdr[2] == 0x4E && hdr[3] == 0x47) {
        if (out_mime) *out_mime = "image/png";
        return true;
    }
    if (hdr[0] == 0xFF && hdr[1] == 0xD8 && hdr[2] == 0xFF) {
        if (out_mime) *out_mime = "image/jpeg";
        return true;
    }
    if (nr >= 6 && hdr[0] == 'G' && hdr[1] == 'I' && hdr[2] == 'F' && hdr[3] == '8' &&
        (hdr[4] == '7' || hdr[4] == '9') && hdr[5] == 'a') {
        if (out_mime) *out_mime = "image/gif";
        return true;
    }
    if (nr >= 12 && hdr[0] == 'R' && hdr[1] == 'I' && hdr[2] == 'F' && hdr[3] == 'F' &&
        hdr[8] == 'W' && hdr[9] == 'E' && hdr[10] == 'B' && hdr[11] == 'P') {
        if (out_mime) *out_mime = "image/webp";
        return true;
    }
    return false;
}

static void ag_expand_local_path(const char *buf, const char *workdir,
                                 char *out_path, size_t out_cap) {
    if (buf[0] == '~' && (buf[1] == '/' || buf[1] == '\\')) {
        const char *home = getenv("HOME");
#ifdef _WIN32
        if (!home || !home[0]) home = getenv("USERPROFILE");
#endif
        if (home && home[0]) snprintf(out_path, out_cap, "%s%s", home, buf + 1);
        else snprintf(out_path, out_cap, "%s", buf);
    } else {
        bool is_abs = (buf[0] == '/' || buf[0] == '\\' ||
                       (isalpha((unsigned char)buf[0]) && buf[1] == ':' &&
                        (buf[2] == '/' || buf[2] == '\\')));
        if (!is_abs && workdir && workdir[0]) {
            size_t wlen = strlen(workdir);
            while (wlen > 1 && (workdir[wlen - 1] == '/' || workdir[wlen - 1] == '\\')) --wlen;
            const char *rel = buf;
            if (rel[0] == '.' && (rel[1] == '/' || rel[1] == '\\')) rel += 2;
            snprintf(out_path, out_cap, "%.*s/%s", (int)wlen, workdir, rel);
        } else {
            snprintf(out_path, out_cap, "%s", buf);
        }
    }
}

static bool ag_resolve_image_candidate(const char *raw, const char *workdir,
                                       char *out_path, size_t out_cap) {
    if (!raw || !raw[0] || !out_path || out_cap == 0) return false;
    out_path[0] = '\0';
    while (*raw == ' ' || *raw == '\t') ++raw;
    if (!raw[0]) return false;
    if (!ag_has_image_ext(raw)) return false;

    char buf[MCODE_PATH_MAX] = "";
    if (ag_starts_with_icase(raw, "file://")) {
        const char *p = raw + 7;
        if (ag_starts_with_icase(p, "localhost/")) p += 9;
#ifdef _WIN32
        if (p[0] == '/' && isalpha((unsigned char)p[1]) && p[2] == ':') ++p;
#endif
        size_t w = 0;
        while (*p && *p != '?' && *p != '#' && w + 1 < sizeof buf) {
            if (*p == '%' && p[1] && p[2]) {
                int hi = ag_hex_nibble(p[1]);
                int lo = ag_hex_nibble(p[2]);
                if (hi >= 0 && lo >= 0) {
                    buf[w++] = (char)((hi << 4) | lo);
                    p += 3;
                    continue;
                }
            }
            buf[w++] = *p++;
        }
        buf[w] = '\0';
    } else {
        /* Reject non-file URI schemes */
        if (isalpha((unsigned char)raw[0])) {
            const char *q = raw + 1;
            while (*q && (isalnum((unsigned char)*q) || *q == '+' || *q == '-' || *q == '.')) ++q;
            if (q[0] == ':' && q[1] == '/' && q[2] == '/') return false;
        }
        snprintf(buf, sizeof buf, "%s", raw);
    }
    if (!buf[0]) return false;
    ag_expand_local_path(buf, workdir, out_path, out_cap);
    return ag_probe_image_file(out_path, NULL);
}

static void ag_add_unique_img(const char *raw, const char *workdir,
                              char out[][MCODE_PATH_MAX], int *count, int max_imgs) {
    if (*count >= max_imgs || !raw || !raw[0]) return;
    char resolved[MCODE_PATH_MAX] = "";
    if (!ag_resolve_image_candidate(raw, workdir, resolved, sizeof resolved)) return;
    for (int i = 0; i < *count; ++i) {
        if (strcmp(out[i], resolved) == 0) return;
    }
    snprintf(out[(*count)++], MCODE_PATH_MAX, "%s", resolved);
}

static bool ag_is_tok_delim(unsigned char c) {
    return isspace(c) || c == ')' || c == ']' || c == '>' || c == '"' || c == '\'' || c == ',' || c == ';';
}

static size_t ag_find_spaced_img_end(const char *s, size_t len, size_t start) {
    static const char *const k_exts[] = { ".png", ".jpg", ".jpeg", ".gif", ".webp" };
    size_t line_end = start;
    while (line_end < len && s[line_end] != '\n' && s[line_end] != '\r') ++line_end;
    if (line_end - start >= MCODE_PATH_MAX) line_end = start + MCODE_PATH_MAX - 1;
    for (size_t p = start; p < line_end; ++p) {
        if (s[p] != '.') continue;
        for (size_t ei = 0; ei < sizeof k_exts / sizeof k_exts[0]; ++ei) {
            size_t elen = strlen(k_exts[ei]);
            if (p + elen <= line_end && ag_starts_with_icase(s + p, k_exts[ei])) {
                size_t after = p + elen;
                if (after == line_end || ag_is_tok_delim((unsigned char)s[after])) return after;
            }
        }
    }
    return 0;
}

static bool ag_resolve_explicit_image_path(const char *raw, const char *workdir,
                                           char *out_path, size_t out_cap) {
    if (!raw || !raw[0] || !out_path || out_cap == 0) return false;
    out_path[0] = '\0';
    while (*raw == ' ' || *raw == '\t') ++raw;
    if (!raw[0]) return false;
    ag_expand_local_path(raw, workdir, out_path, out_cap);
    return file_exists_nonempty(out_path);
}

static int collect_prompt_local_images(const char *s,
                                       const char *const *extra_images, int extra_count,
                                       const char *workdir,
                                       char out[][MCODE_PATH_MAX], int max_imgs);

static int extract_prompt_local_images(const char *s, const char *workdir,
                                       char out[][MCODE_PATH_MAX], int max_imgs) {
    int count = 0;
    if (!s || !s[0] || max_imgs <= 0) return 0;
    size_t len = strlen(s);
    size_t i = 0;
    while (i < len && count < max_imgs) {
        if (s[i] == '@' && (i == 0 || isspace((unsigned char)s[i - 1]) || s[i - 1] == '(') &&
            i + 1 < len && !isspace((unsigned char)s[i + 1])) {
            size_t start = i + 1;
            if (s[start] == '"' || s[start] == '\'') {
                char q = s[start++];
                size_t end = start;
                while (end < len && s[end] != q && s[end] != '\n' && s[end] != '\r') ++end;
                char tok[MCODE_PATH_MAX];
                size_t tl = end - start;
                if (tl >= sizeof tok) tl = sizeof tok - 1;
                memcpy(tok, s + start, tl);
                tok[tl] = '\0';
                ag_add_unique_img(tok, workdir, out, &count, max_imgs);
                i = (end < len && s[end] == q) ? end + 1 : end;
                continue;
            }
            size_t end = start;
            while (end < len && !ag_is_tok_delim((unsigned char)s[end])) ++end;
            char tok[MCODE_PATH_MAX];
            size_t tl = end - start;
            if (tl >= sizeof tok) tl = sizeof tok - 1;
            memcpy(tok, s + start, tl);
            tok[tl] = '\0';
            while (tl > 0 && (tok[tl - 1] == '.' || tok[tl - 1] == ':')) tok[--tl] = '\0';
            int before = count;
            ag_add_unique_img(tok, workdir, out, &count, max_imgs);
            if (count == before) {
                size_t sp_end = ag_find_spaced_img_end(s, len, start);
                if (sp_end > end) {
                    tl = sp_end - start;
                    if (tl >= sizeof tok) tl = sizeof tok - 1;
                    memcpy(tok, s + start, tl);
                    tok[tl] = '\0';
                    ag_add_unique_img(tok, workdir, out, &count, max_imgs);
                    if (count > before) end = sp_end;
                }
            }
            i = end;
            continue;
        }
        bool bound = (i == 0 || isspace((unsigned char)s[i - 1]) || s[i - 1] == '(' ||
                      s[i - 1] == '<' || s[i - 1] == '"' || s[i - 1] == '\'');
        if (bound) {
            bool is_furi = ag_starts_with_icase(s + i, "file://");
            bool is_home = (s[i] == '~' && i + 1 < len && (s[i + 1] == '/' || s[i + 1] == '\\'));
            bool is_abs = (s[i] == '/' && i + 1 < len && !isspace((unsigned char)s[i + 1]) && s[i + 1] != '/');
            if (is_furi || is_home || is_abs) {
                size_t end = i;
                while (end < len && !ag_is_tok_delim((unsigned char)s[end])) ++end;
                char tok[MCODE_PATH_MAX];
                size_t tl = end - i;
                if (tl >= sizeof tok) tl = sizeof tok - 1;
                memcpy(tok, s + i, tl);
                tok[tl] = '\0';
                while (tl > 0 && (tok[tl - 1] == '.' || tok[tl - 1] == ':')) tok[--tl] = '\0';
                int before = count;
                ag_add_unique_img(tok, workdir, out, &count, max_imgs);
                if (count == before && !is_furi) {
                    size_t sp_end = ag_find_spaced_img_end(s, len, i);
                    if (sp_end > end) {
                        tl = sp_end - i;
                        if (tl >= sizeof tok) tl = sizeof tok - 1;
                        memcpy(tok, s + i, tl);
                        tok[tl] = '\0';
                        ag_add_unique_img(tok, workdir, out, &count, max_imgs);
                        if (count > before) end = sp_end;
                    }
                }
                i = end;
                continue;
            }
        }
        ++i;
    }
    return count;
}

static int collect_prompt_local_images(const char *s,
                                       const char *const *extra_images, int extra_count,
                                       const char *workdir,
                                       char out[][MCODE_PATH_MAX], int max_imgs) {
    int count = 0;
    if (max_imgs <= 0) return 0;
    for (int i = 0; extra_images && i < extra_count && count < max_imgs; ++i) {
        char resolved[MCODE_PATH_MAX] = "";
        if (!ag_resolve_explicit_image_path(extra_images[i], workdir, resolved, sizeof resolved)) {
            continue;
        }
        bool dup = false;
        for (int j = 0; j < count; ++j) {
            if (strcmp(out[j], resolved) == 0) { dup = true; break; }
        }
        if (!dup) {
            snprintf(out[count++], MCODE_PATH_MAX, "%s", resolved);
        }
    }
    if (s && s[0] && count < max_imgs) {
        char (*inline_paths)[MCODE_PATH_MAX] = calloc((size_t)MCODE_MAX_PROMPT_IMAGES, sizeof *inline_paths);
        if (inline_paths) {
            int n_inline = extract_prompt_local_images(s, workdir, inline_paths, MCODE_MAX_PROMPT_IMAGES);
            for (int i = 0; i < n_inline && count < max_imgs; ++i) {
                bool dup = false;
                for (int j = 0; j < count; ++j) {
                    if (strcmp(out[j], inline_paths[i]) == 0) { dup = true; break; }
                }
                if (!dup) {
                    snprintf(out[count++], MCODE_PATH_MAX, "%s", inline_paths[i]);
                }
            }
            free(inline_paths);
        }
    }
    return count;
}

static bool encode_file_base64(const char *path, const char **out_mime, char **out_b64) {
    if (out_mime) *out_mime = NULL;
    if (out_b64) *out_b64 = NULL;
    const char *mime = NULL;
    if (!ag_probe_image_file(path, &mime)) return false;

    FILE *f = fopen(path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long sz = ftell(f);
    if (sz <= 0 || sz > MCODE_PROMPT_IMAGE_MAX_BYTES) { fclose(f); return false; }
    fseek(f, 0, SEEK_SET);

    unsigned char *raw = malloc((size_t)sz);
    if (!raw) { fclose(f); return false; }
    size_t nr = fread(raw, 1, (size_t)sz, f);
    fclose(f);
    if (nr != (size_t)sz) { free(raw); return false; }

    static const char k_b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t out_len = ((nr + 2) / 3) * 4;
    char *b64 = malloc(out_len + 1);
    if (!b64) { free(raw); return false; }
    size_t w = 0;
    for (size_t i = 0; i < nr; i += 3) {
        uint32_t v = ((uint32_t)raw[i] << 16);
        if (i + 1 < nr) v |= ((uint32_t)raw[i + 1] << 8);
        if (i + 2 < nr) v |= (uint32_t)raw[i + 2];
        b64[w++] = k_b64[(v >> 18) & 63];
        b64[w++] = k_b64[(v >> 12) & 63];
        b64[w++] = (i + 1 < nr) ? k_b64[(v >> 6) & 63] : '=';
        b64[w++] = (i + 2 < nr) ? k_b64[v & 63] : '=';
    }
    b64[w] = '\0';
    free(raw);
    if (out_mime) *out_mime = mime;
    if (out_b64) *out_b64 = b64;
    else free(b64);
    return true;
}

typedef struct pending_approval_item {
    approval_rpc_kind kind;
    bool rpc_id_is_str;
    char rpc_id_str[128];
    int64_t rpc_id_num;
    char allow_opt[64];
    char allow_always_opt[64];
    char deny_opt[64];
    bool codex_use_amendment;
    char *payload_json;
    char *title;
    char *tool_name;
    char *command;
    char *reason;
    char *details;
    bool can_allow_session;
    struct pending_approval_item *next;
} pending_approval_item;

static void approval_item_free(pending_approval_item *it) {
    if (!it) return;
    free(it->payload_json);
    free(it->title);
    free(it->tool_name);
    free(it->command);
    free(it->reason);
    free(it->details);
    free(it);
}

static void approval_queue_clear_locked(mcode_agent_run *run) {
    pending_approval_item *cur = run->approval_head;
    run->approval_head = NULL;
    run->approval_tail = NULL;
    while (cur) {
        pending_approval_item *next = cur->next;
        approval_item_free(cur);
        cur = next;
    }
}

static agent_ev *approval_make_ev(const pending_approval_item *it) {
    if (!it) return NULL;
    agent_ev *ev = calloc(1, sizeof *ev);
    if (!ev) return NULL;
    ev->kind = EV_APPROVAL_REQUEST;
    ev->text = dup_or_null(it->title);
    ev->tool_name = dup_or_null(it->tool_name);
    ev->tool_detail = dup_or_null(it->command);
    ev->extra_a = dup_or_null(it->reason);
    ev->extra_b = dup_or_null(it->details);
    ev->flag = it->can_allow_session;
    return ev;
}

static void approval_item_set_rpc_id(pending_approval_item *it, yyjson_val *id_val) {
    if (!it) return;
    it->rpc_id_is_str = false;
    it->rpc_id_str[0] = '\0';
    it->rpc_id_num = 0;
    if (yyjson_is_str(id_val)) {
        it->rpc_id_is_str = true;
        snprintf(it->rpc_id_str, sizeof it->rpc_id_str, "%s", yyjson_get_str(id_val));
    } else if (yyjson_is_int(id_val)) {
        it->rpc_id_num = yyjson_get_sint(id_val);
    } else if (yyjson_is_num(id_val)) {
        it->rpc_id_num = (int64_t)yyjson_get_num(id_val);
    }
}

static bool approval_item_matches_id(const pending_approval_item *it, yyjson_val *id_val,
                                     const char *str_id) {
    if (!it) return false;
    if (str_id && str_id[0]) {
        return it->rpc_id_is_str && strcmp(it->rpc_id_str, str_id) == 0;
    }
    if (!id_val || yyjson_is_null(id_val)) return true;
    if (yyjson_is_str(id_val)) {
        return it->rpc_id_is_str && strcmp(it->rpc_id_str, yyjson_get_str(id_val)) == 0;
    }
    if (yyjson_is_int(id_val)) {
        return !it->rpc_id_is_str && it->rpc_id_num == yyjson_get_sint(id_val);
    }
    if (yyjson_is_num(id_val)) {
        return !it->rpc_id_is_str && it->rpc_id_num == (int64_t)yyjson_get_num(id_val);
    }
    return false;
}

static void approval_queue_push(mcode_agent_run *run, pending_approval_item *it) {
    if (!run || !it) {
        approval_item_free(it);
        return;
    }
    agent_ev *ev = approval_make_ev(it);
    mcode_mutex_lock(&run->mu);
    bool was_empty = (run->approval_head == NULL);
    it->next = NULL;
    if (run->approval_tail) run->approval_tail->next = it;
    else run->approval_head = it;
    run->approval_tail = it;
    mcode_mutex_unlock(&run->mu);

    if (was_empty && ev) {
        push_ev(run, ev);
        emit_simple(run, EV_STATUS, "Waiting for approval...");
    } else {
        ev_free(ev);
    }
}

static void approval_queue_cancel(mcode_agent_run *run, yyjson_val *id_val, const char *str_id) {
    if (!run) return;
    bool head_changed = false;
    agent_ev *next_ev = NULL;
    mcode_mutex_lock(&run->mu);
    pending_approval_item *prev = NULL;
    pending_approval_item *cur = run->approval_head;
    while (cur) {
        pending_approval_item *next = cur->next;
        if (approval_item_matches_id(cur, id_val, str_id)) {
            if (!prev) {
                run->approval_head = next;
                head_changed = true;
            } else {
                prev->next = next;
            }
            if (cur == run->approval_tail) {
                run->approval_tail = prev;
            }
            approval_item_free(cur);
            cur = next;
            continue;
        }
        prev = cur;
        cur = next;
    }
    if (head_changed && run->approval_head) {
        next_ev = approval_make_ev(run->approval_head);
    }
    mcode_mutex_unlock(&run->mu);

    if (head_changed) {
        if (next_ev) {
            push_ev(run, next_ev);
            emit_simple(run, EV_STATUS, "Waiting for approval...");
        } else {
            emit_simple(run, EV_APPROVAL_CLEAR, NULL);
        }
    }
}

static void *run_writer_main(void *arg) {
    mcode_agent_run *run = (mcode_agent_run *)arg;
    for (;;) {
        mcode_mutex_lock(&run->mu);
        while (!run->write_head && !run->writer_stop) {
            (void)mcode_cond_timedwait_ms(&run->write_cond, &run->mu, -1);
        }
        run_write_item *item = run->write_head;
        if (item) {
            run->write_head = item->next;
            if (!run->write_head) run->write_tail = NULL;
        }
        bool stop = run->writer_stop;
        mcode_proc *proc = run->proc;
        mcode_mutex_unlock(&run->mu);

        if (!item) {
            if (stop) break;
            continue;
        }
        if (!stop && proc) {
            (void)mcode_proc_write(proc, item->data, item->len);
        }
        free(item->data);
        free(item);
    }
    return NULL;
}

static bool send_json_doc(mcode_proc *proc, yyjson_mut_doc *doc) {
    if (!proc || !doc) return false;
    size_t len = 0;
    yyjson_write_err werr;
    char *s = yyjson_mut_write_opts(doc, 0, NULL, &len, &werr);
    if (!s) {
        app_log_error("Agent JSON write failed: %s", werr.msg ? werr.msg : "unknown");
        return false;
    }
    char *line = malloc(len + 2);
    if (!line) {
        free(s);
        return false;
    }
    memcpy(line, s, len);
    line[len] = '\n';
    line[len + 1] = '\0';
    free(s);
    bool ok = mcode_proc_write(proc, line, len + 1);
    free(line);
    return ok;
}

static bool send_json_doc_run(mcode_agent_run *run, yyjson_mut_doc *doc) {
    if (!run || !doc) return false;
    size_t len = 0;
    yyjson_write_err werr;
    char *s = yyjson_mut_write_opts(doc, 0, NULL, &len, &werr);
    if (!s) {
        app_log_error("Agent JSON write failed: %s", werr.msg ? werr.msg : "unknown");
        return false;
    }
    char *line = malloc(len + 2);
    if (!line) {
        free(s);
        return false;
    }
    memcpy(line, s, len);
    line[len] = '\n';
    line[len + 1] = '\0';
    free(s);

    mcode_mutex_lock(&run->mu);
    mcode_proc *proc = run->proc;
    if (!proc) {
        mcode_mutex_unlock(&run->mu);
        free(line);
        return false;
    }
    bool use_async = (len + 1 > 4096 || run->writer_started || run->write_head != NULL);
    if (use_async) {
        if (run->writer_stop) {
            mcode_mutex_unlock(&run->mu);
            free(line);
            return false;
        }
        run_write_item *item = calloc(1, sizeof *item);
        if (!item) {
            mcode_mutex_unlock(&run->mu);
            free(line);
            return false;
        }
        item->data = line;
        item->len = len + 1;
        if (!run->writer_started) {
            if (!mcode_thread_create(&run->writer_thread, run_writer_main, run)) {
                mcode_mutex_unlock(&run->mu);
                free(item->data);
                free(item);
                return false;
            }
            run->writer_started = true;
        }
        if (run->write_tail) run->write_tail->next = item;
        else run->write_head = item;
        run->write_tail = item;
        mcode_cond_broadcast(&run->write_cond);
        mcode_mutex_unlock(&run->mu);
        return true;
    }
    mcode_mutex_unlock(&run->mu);

    bool ok = mcode_proc_write(proc, line, len + 1);
    free(line);
    return ok;
}

static void rpc_add_saved_id(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                             bool is_str, const char *id_str, int64_t id_num) {
    if (is_str) {
        yyjson_mut_obj_add_strcpy(doc, obj, "id", id_str ? id_str : "");
    } else {
        yyjson_mut_obj_add_sint(doc, obj, "id", id_num);
    }
}

static const char *jstr(yyjson_val *obj, const char *key) {
    if (!yyjson_is_obj(obj)) return NULL;
    yyjson_val *v = yyjson_obj_get(obj, key);
    return yyjson_is_str(v) ? yyjson_get_str(v) : NULL;
}

static int64_t ji64(yyjson_val *obj, const char *key) {
    if (!yyjson_is_obj(obj)) return 0;
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (yyjson_is_sint(v)) return yyjson_get_sint(v);
    if (yyjson_is_uint(v)) return (int64_t)yyjson_get_uint(v);
    if (yyjson_is_num(v)) return (int64_t)yyjson_get_num(v);
    return 0;
}

static int clamp_percent(int pct) {
    if (pct < 0) return 0;
    if (pct > 100) return 100;
    return pct;
}

static void parse_codex_rate_window(yyjson_val *w, mcode_rate_window *out) {
    if (!yyjson_is_obj(w) || !out) return;
    yyjson_val *pct_v = yyjson_obj_get(w, "usedPercent");
    if (!yyjson_is_num(pct_v)) return;
    out->available = true;
    out->used_percent = clamp_percent((int)(yyjson_get_num(pct_v) + 0.5));
    int64_t mins = ji64(w, "windowDurationMins");
    if (mins > 0) out->window_mins = mins;
    int64_t resets = ji64(w, "resetsAt");
    if (resets > 0) out->resets_at = resets;
}

static bool parse_codex_rate_snapshot(yyjson_val *rl, mcode_provider_quota *out) {
    if (!yyjson_is_obj(rl) || !out) return false;
    bool got = false;
    const char *plan = jstr(rl, "planType");
    if (plan && plan[0]) {
        snprintf(out->plan, sizeof out->plan, "%s", plan);
    }
    yyjson_val *prim = yyjson_obj_get(rl, "primary");
    if (yyjson_is_obj(prim)) {
        parse_codex_rate_window(prim, &out->primary);
        if (out->primary.available) got = true;
    }
    yyjson_val *sec = yyjson_obj_get(rl, "secondary");
    if (yyjson_is_obj(sec)) {
        parse_codex_rate_window(sec, &out->secondary);
        if (out->secondary.available) got = true;
    }
    yyjson_val *cred = yyjson_obj_get(rl, "credits");
    if (yyjson_is_obj(cred)) {
        yyjson_val *hc = yyjson_obj_get(cred, "hasCredits");
        yyjson_val *un = yyjson_obj_get(cred, "unlimited");
        if (yyjson_is_bool(hc)) out->has_credits = yyjson_get_bool(hc);
        if (yyjson_is_bool(un)) out->unlimited_credits = yyjson_get_bool(un);
        const char *bal = jstr(cred, "balance");
        if (bal && bal[0]) {
            snprintf(out->credits_balance, sizeof out->credits_balance, "%s", bal);
        }
    }
    if (got) {
        out->available = true;
        out->updated_mono = mcode_now_mono();
        out->updated_epoch = mcode_now_epoch();
        out->error[0] = '\0';
    }
    return got;
}

static void emit_usage_ev(mcode_agent_run *run, int64_t in_tok, int64_t out_tok,
                          int64_t cached_tok, int64_t ctx_tok, int64_t ctx_win,
                          double cost_usd, bool replace) {
    agent_ev *uev = calloc(1, sizeof *uev);
    if (!uev) return;
    uev->kind = EV_USAGE;
    uev->tok_in = in_tok;
    uev->tok_out = out_tok;
    uev->tok_cached = cached_tok;
    uev->tok_ctx = ctx_tok;
    uev->tok_ctx_win = ctx_win;
    uev->dbl_a = cost_usd;
    uev->flag = replace;
    push_ev(run, uev);
}

static void emit_rate_limit_ev(mcode_agent_run *run, const mcode_provider_quota *quota) {
    if (!run || !quota || !quota->available) return;
    agent_ev *ev = calloc(1, sizeof *ev);
    if (!ev) return;
    ev->kind = EV_RATE_LIMIT;
    ev->quota = malloc(sizeof *ev->quota);
    if (!ev->quota) {
        free(ev);
        return;
    }
    *ev->quota = *quota;
    push_ev(run, ev);
}

static void summarize_command_detail(const char *cmd, char *detail, size_t cap) {
    if (!detail || cap == 0) return;
    detail[0] = '\0';
    if (!cmd || !cmd[0]) return;

    const char *p = cmd;
    while (*p == ' ' || *p == '\t') ++p;
    /* Strip common shell wrapper prefixes like "/bin/zsh -lc " or "bash -lc " */
    static const char *const prefixes[] = {
        "/bin/zsh -lc ", "/bin/bash -lc ", "/bin/sh -c ", "zsh -lc ", "bash -lc ", "sh -c "
    };
    for (size_t i = 0; i < sizeof prefixes / sizeof prefixes[0]; ++i) {
        size_t plen = strlen(prefixes[i]);
        if (strncmp(p, prefixes[i], plen) == 0) {
            p += plen;
            break;
        }
    }
    char quote = 0;
    if (*p == '\'' || *p == '"') {
        quote = *p++;
    }

    size_t max_len = cap - 1;
    if (max_len > 92) max_len = 92;
    size_t w = 0;
    bool truncated = false;
    while (*p && w < max_len) {
        if (*p == '\n' || *p == '\r') {
            truncated = true;
            break;
        }
        if (quote && *p == quote && p[1] == '\0') break;
        detail[w++] = *p++;
    }
    if (*p && !truncated) {
        if (!(quote && *p == quote && p[1] == '\0')) truncated = true;
    }
    w = mcode_utf8_truncate_len(detail, w);
    while (w > 0 && (detail[w - 1] == ' ' || detail[w - 1] == '\t')) --w;
    if (truncated && w + 3 < cap) {
        detail[w++] = '.';
        detail[w++] = '.';
        detail[w++] = '.';
    }
    detail[w] = '\0';
    if (!mcode_utf8_is_valid(detail, w)) {
        mcode_str clean;
        mcode_str_init(&clean);
        if (mcode_utf8_sanitize(&clean, detail, w)) {
            mcode_utf8_copy(detail, cap, mcode_str_cstr(&clean));
        }
        mcode_str_free(&clean);
    }
}

static void summarize_tool_input(yyjson_val *input, char *detail, size_t cap) {
    if (!detail || cap == 0) return;
    detail[0] = '\0';
    if (!yyjson_is_obj(input)) return;
    static const char *const keys[] = {
        "file_path", "path", "Path", "AbsolutePath", "TargetFile", "DirectoryPath", "SearchPath",
        "command", "cmd", "CommandLine",
        "pattern", "Pattern", "query", "Query", "url", "Url", "description", "prompt", "Prompt"
    };
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; ++i) {
        const char *v = jstr(input, keys[i]);
        if (v && v[0]) {
            summarize_command_detail(v, detail, cap);
            return;
        }
    }
    yyjson_val *qs = yyjson_obj_get(input, "questions");
    if (yyjson_is_arr(qs)) {
        yyjson_val *q0 = yyjson_arr_get_first(qs);
        const char *qt = yyjson_is_obj(q0) ? jstr(q0, "question") : NULL;
        if (qt && qt[0]) {
            summarize_command_detail(qt, detail, cap);
            return;
        }
    }
}

static char *stringify_json_val(yyjson_val *val) {
    if (!val) return NULL;
    if (yyjson_is_str(val)) return strdup(yyjson_get_str(val));
    return yyjson_val_write(val, YYJSON_WRITE_PRETTY_TWO_SPACES, NULL);
}

/* ---- Claude Code stream-json parser ---- */

static uint64_t splitmix64_next(uint64_t *state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

/* Generate an RFC-4122 v4 UUID string. */
static void make_uuid_v4(uint64_t seq, const void *salt, char out[40]) {
    uint64_t mono_ns = (uint64_t)(mcode_now_mono() * 1e9);
    uint64_t epoch_s = (uint64_t)mcode_now_epoch();
    uint64_t seed = mono_ns ^ (epoch_s << 21) ^ ((uint64_t)(uintptr_t)salt) ^ (seq * 0x9e3779b97f4a7c15ULL);
    uint64_t a = splitmix64_next(&seed);
    uint64_t b = splitmix64_next(&seed);
    /* Set RFC-4122 version 4 and variant 10xx */
    a = (a & 0xffffffffffff0fffULL) | 0x0000000000004000ULL;
    b = (b & 0x3fffffffffffffffULL) | 0x8000000000000000ULL;
    snprintf(out, 40, "%08x-%04x-%04x-%04x-%012llx",
             (unsigned)((a >> 32) & 0xffffffffU),
             (unsigned)((a >> 16) & 0xffffU),
             (unsigned)(a & 0xffffU),
             (unsigned)((b >> 48) & 0xffffU),
             (unsigned long long)(b & 0x0000ffffffffffffULL));
}

/* Generate an RFC-4122 v4 UUID string (caller must hold run->mu). */
static void claude_make_uuid_locked(mcode_agent_run *run, char out[40]) {
    uint64_t seq = (uint64_t)(++run->next_rpc_id);
    make_uuid_v4(seq, run, out);
}

static bool claude_ctl_send_user_msg(mcode_agent_run *run, const char *uuid,
                                     const char *priority, const char *text,
                                     const char *const *images, int image_count) {
    bool has_text = (text && text[0]);
    bool has_imgs = (images && image_count > 0);
    if (!run || !run->proc || (!has_text && !has_imgs)) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "user");
    if (uuid && uuid[0]) {
        yyjson_mut_obj_add_strcpy(doc, root, "uuid", uuid);
    }
    if (priority && priority[0]) {
        yyjson_mut_obj_add_strcpy(doc, root, "priority", priority);
    }
    yyjson_mut_val *msg = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, msg, "role", "user");

    char (*img_paths)[MCODE_PATH_MAX] = calloc((size_t)MCODE_MAX_PROMPT_IMAGES, sizeof *img_paths);
    int img_count = img_paths
        ? collect_prompt_local_images(text, images, image_count, run->init_cwd,
                                      img_paths, MCODE_MAX_PROMPT_IMAGES)
        : 0;
    if (!has_text && img_count == 0) {
        free(img_paths);
        yyjson_mut_doc_free(doc);
        return false;
    }
    mcode_str wire_text;
    mcode_str_init(&wire_text);
    if (has_text) mcode_str_append_cstr(&wire_text, text);

    if (img_count > 0) {
        yyjson_mut_val *carr = yyjson_mut_arr(doc);
        int added = 0;
        for (int ii = 0; ii < img_count; ++ii) {
            const char *mime = NULL;
            char *b64 = NULL;
            if (encode_file_base64(img_paths[ii], &mime, &b64)) {
                yyjson_mut_val *im = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_str(doc, im, "type", "image");
                yyjson_mut_val *src = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_str(doc, src, "type", "base64");
                yyjson_mut_obj_add_strcpy(doc, src, "media_type", mime);
                yyjson_mut_obj_add_strcpy(doc, src, "data", b64);
                yyjson_mut_obj_add_val(doc, im, "source", src);
                yyjson_mut_arr_append(carr, im);
                free(b64);
                ++added;
            } else {
                if (wire_text.len > 0) mcode_str_append_cstr(&wire_text, "\n");
                mcode_str_append_cstr(&wire_text, "[Attached image file: ");
                mcode_str_append_cstr(&wire_text, img_paths[ii]);
                mcode_str_append_cstr(&wire_text, "]");
            }
        }
        if (added > 0) {
            if (wire_text.len > 0) {
                yyjson_mut_val *tp = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_str(doc, tp, "type", "text");
                yyjson_mut_obj_add_strcpy(doc, tp, "text", mcode_str_cstr(&wire_text));
                yyjson_mut_arr_append(carr, tp);
            }
            yyjson_mut_obj_add_val(doc, msg, "content", carr);
        } else {
            yyjson_mut_obj_add_strcpy(doc, msg, "content", mcode_str_cstr(&wire_text));
        }
    } else {
        yyjson_mut_obj_add_strcpy(doc, msg, "content", mcode_str_cstr(&wire_text));
    }
    free(img_paths);
    mcode_str_free(&wire_text);
    yyjson_mut_obj_add_val(doc, root, "message", msg);
    bool ok = send_json_doc_run(run, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

static void claude_mark_steer_started(mcode_agent_run *run, const char *uuid) {
    if (!run || !uuid || !uuid[0]) return;
    mcode_mutex_lock(&run->mu);
    run->claude_seen_replay_support = true;
    for (int i = 0; i < run->claude_steer_count; ++i) {
        if (strcmp(run->claude_steers[i].uuid, uuid) == 0) {
            run->claude_steers[i].started = true;
            run->claude_waiting_steer_at = 0.0;
            break;
        }
    }
    mcode_mutex_unlock(&run->mu);
}

static void claude_reject_steer_uuid(mcode_agent_run *run, const char *uuid) {
    if (!run || !uuid || !uuid[0]) return;
    char *rejected_text = NULL;
    mcode_image_list rejected_imgs;
    mcode_image_list_init(&rejected_imgs);
    bool close_now = false;
    mcode_mutex_lock(&run->mu);
    for (int i = 0; i < run->claude_steer_count; ++i) {
        if (strcmp(run->claude_steers[i].uuid, uuid) == 0 && !run->claude_steers[i].started) {
            rejected_text = run->claude_steers[i].text;
            rejected_imgs = run->claude_steers[i].images;
            for (int j = i + 1; j < run->claude_steer_count; ++j) {
                run->claude_steers[j - 1] = run->claude_steers[j];
            }
            run->claude_steer_count--;
            break;
        }
    }
    if (run->claude_waiting_steer_at > 0.0) {
        int unstarted = 0;
        for (int i = 0; i < run->claude_steer_count; ++i) {
            if (!run->claude_steers[i].started && !run->claude_steers[i].completed) {
                ++unstarted;
            }
        }
        if (unstarted == 0) {
            run->claude_waiting_steer_at = 0.0;
            run->rpc_turn_done = true;
            close_now = true;
        }
    }
    mcode_mutex_unlock(&run->mu);

    if ((rejected_text && rejected_text[0]) || rejected_imgs.count > 0) {
        emit_steer_rejected(run, rejected_text, &rejected_imgs);
    }
    free(rejected_text);
    mcode_image_list_free(&rejected_imgs);
    if (close_now && run->proc) {
        mcode_proc_close_stdin(run->proc);
    }
}

static void parse_claude_json(mcode_agent_run *run, yyjson_val *root) {
    const char *type = jstr(root, "type");
    const char *sid = jstr(root, "session_id");
    if (sid && sid[0]) emit_simple(run, EV_SESSION, sid);
    if (!type) return;

    if (strcmp(type, "system") == 0) {
        const char *subtype = jstr(root, "subtype");
        if (subtype && strcmp(subtype, "status") == 0) {
            const char *st = jstr(root, "status");
            if (st && strcmp(st, "compacting") == 0) {
                emit_simple(run, EV_STATUS, "Compacting context...");
            }
            if (run->proto == AGENT_PROTO_CLAUDE_CTL) {
                yyjson_val *uuids = yyjson_obj_get(root, "user_message_uuids");
                if (yyjson_is_arr(uuids)) {
                    size_t idx, max;
                    yyjson_val *item;
                    yyjson_arr_foreach(uuids, idx, max, item) {
                        if (yyjson_is_str(item)) {
                            claude_mark_steer_started(run, yyjson_get_str(item));
                        }
                    }
                }
            }
        } else if (subtype && strcmp(subtype, "compact_boundary") == 0) {
            emit_notice_ev(run, "Context compacted", CUI_TONE_NEUTRAL);
        } else if (subtype && (strcmp(subtype, "task_started") == 0 ||
                               strcmp(subtype, "task_progress") == 0 ||
                               strcmp(subtype, "task_notification") == 0)) {
            const char *tid = jstr(root, "task_id");
            const char *desc = jstr(root, "description");
            const char *summary = jstr(root, "summary");
            const char *st = jstr(root, "status");
            if (tid && tid[0]) {
                emit_tool_start(run, tid, "subagent", desc ? desc : "", desc ? desc : "");
                if (strcmp(subtype, "task_notification") == 0) {
                    bool failed = st && (strcmp(st, "failed") == 0 || strcmp(st, "error") == 0);
                    emit_tool_result(run, tid, summary ? summary : (st ? st : "Done"), failed);
                } else {
                    char msg[160];
                    snprintf(msg, sizeof msg, "Subagent: %s",
                             (desc && desc[0]) ? desc : "working...");
                    emit_simple(run, EV_STATUS, msg);
                }
            }
        }
        return;
    }

    if (strcmp(type, "command_lifecycle") == 0 && run->proto == AGENT_PROTO_CLAUDE_CTL) {
        mcode_mutex_lock(&run->mu);
        run->claude_seen_replay_support = true;
        mcode_mutex_unlock(&run->mu);
        const char *cmd_uuid = jstr(root, "command_uuid");
        if (!cmd_uuid || !cmd_uuid[0]) cmd_uuid = jstr(root, "uuid");
        const char *state = jstr(root, "state");
        if (cmd_uuid && cmd_uuid[0] && state) {
            if (strcmp(state, "started") == 0) {
                claude_mark_steer_started(run, cmd_uuid);
            } else if (strcmp(state, "discarded") == 0 || strcmp(state, "refused") == 0) {
                claude_reject_steer_uuid(run, cmd_uuid);
            }
        }
        return;
    }

    if (strcmp(type, "control_cancel_request") == 0 && run->proto == AGENT_PROTO_CLAUDE_CTL) {
        const char *rid = jstr(root, "request_id");
        approval_queue_cancel(run, NULL, (rid && rid[0]) ? rid : NULL);
        bool cleared_q = false;
        mcode_mutex_lock(&run->mu);
        if (run->question_pending &&
            (!rid || !rid[0] || strcmp(run->question_rpc_id_str, rid) == 0)) {
            run->question_pending = false;
            cleared_q = true;
        }
        mcode_mutex_unlock(&run->mu);
        if (cleared_q) emit_simple(run, EV_QUESTION_CLEAR, NULL);
        return;
    }

    if (strcmp(type, "control_request") == 0 && run->proto == AGENT_PROTO_CLAUDE_CTL) {
        const char *rid = jstr(root, "request_id");
        yyjson_val *req = yyjson_obj_get(root, "request");
        const char *subtype = jstr(req, "subtype");
        if (rid && rid[0] && subtype && strcmp(subtype, "can_use_tool") == 0) {
            const char *tname = jstr(req, "tool_name");
            if (!tname || !tname[0]) tname = "tool";
            yyjson_val *inp = yyjson_obj_get(req, "input");

            /* Interactive AskUserQuestion tool: present structured options UI instead of raw JSON */
            if (strcmp(tname, "AskUserQuestion") == 0 && yyjson_is_obj(inp)) {
                mcode_pending_question *pq = calloc(1, sizeof *pq);
                if (pq && parse_questions_array(yyjson_obj_get(inp, "questions"), true, pq)) {
                    char *compact_inp = yyjson_val_write(inp, 0, NULL);
                    mcode_mutex_lock(&run->mu);
                    run->question_pending = true;
                    run->question_kind = QUESTION_KIND_CLAUDE;
                    run->question_rpc_id_is_str = true;
                    snprintf(run->question_rpc_id_str, sizeof run->question_rpc_id_str, "%s", rid);
                    free(run->question_payload_json);
                    run->question_payload_json = compact_inp ? compact_inp : strdup("{}");
                    mcode_mutex_unlock(&run->mu);
                    emit_question_request_ev(run, pq);
                    free(pq);
                    return;
                }
                free(pq);
            }

            /* ExitPlanMode: emit proposed plan block if included and ask cleanly */
            bool is_exit_plan = (strcmp(tname, "ExitPlanMode") == 0);
            const char *plan_text = (is_exit_plan && yyjson_is_obj(inp)) ? jstr(inp, "plan") : NULL;
            if (plan_text && plan_text[0]) {
                emit_simple(run, EV_PLAN_SET, plan_text);
            }

            const char *reason = jstr(req, "decision_reason");
            const char *blocked = jstr(req, "blocked_path");
            char detail[256] = "";
            summarize_tool_input(inp, detail, sizeof detail);
            char *compact_inp = inp ? yyjson_val_write(inp, 0, NULL) : strdup("{}");
            char *pretty_inp = is_exit_plan && plan_text && plan_text[0]
                ? strdup(plan_text)
                : stringify_json_val(inp);

            char title[160];
            if (is_exit_plan) {
                snprintf(title, sizeof title, "Approve plan & start implementing?");
            } else {
                snprintf(title, sizeof title, "Allow %s?", tname);
            }
            char full_reason[512] = "";
            if (reason && reason[0] && blocked && blocked[0]) {
                snprintf(full_reason, sizeof full_reason, "%s (%s)", reason, blocked);
            } else if (reason && reason[0]) {
                snprintf(full_reason, sizeof full_reason, "%s", reason);
            } else if (blocked && blocked[0]) {
                snprintf(full_reason, sizeof full_reason, "Path: %s", blocked);
            }

            pending_approval_item *ait = calloc(1, sizeof *ait);
            if (ait) {
                ait->kind = APPROVAL_KIND_CLAUDE_TOOL;
                ait->rpc_id_is_str = true;
                snprintf(ait->rpc_id_str, sizeof ait->rpc_id_str, "%s", rid);
                ait->payload_json = compact_inp ? compact_inp : strdup("{}");
                ait->title = dup_or_null(title);
                ait->tool_name = dup_or_null(tname);
                ait->command = dup_or_null(is_exit_plan ? "" : detail);
                ait->reason = dup_or_null(full_reason);
                ait->details = dup_or_null(pretty_inp ? pretty_inp : "");
                ait->can_allow_session = false;
                approval_queue_push(run, ait);
            } else {
                free(compact_inp);
            }
            free(pretty_inp);
        }
        return;
    }

    if (strcmp(type, "stream_event") == 0) {
        yyjson_val *ev = yyjson_obj_get(root, "event");
        if (!yyjson_is_obj(ev)) return;
        const char *et = jstr(ev, "type");
        if (!et) return;

        if (strcmp(et, "content_block_start") == 0) {
            yyjson_val *cb = yyjson_obj_get(ev, "content_block");
            const char *cbt = jstr(cb, "type");
            if (cbt && strcmp(cbt, "thinking") == 0) {
                emit_simple(run, EV_STATUS, "Thinking...");
            } else if (cbt && strcmp(cbt, "tool_use") == 0) {
                const char *tid = jstr(cb, "id");
                const char *tname = jstr(cb, "name");
                snprintf(run->active_tool_id, sizeof run->active_tool_id, "%s", tid ? tid : "");
                emit_tool_start(run, tid, tname ? tname : "tool", "", "");
                char st[160];
                snprintf(st, sizeof st, "Running %s...", tname ? tname : "tool");
                emit_simple(run, EV_STATUS, st);
            }
        } else if (strcmp(et, "content_block_delta") == 0) {
            yyjson_val *delta = yyjson_obj_get(ev, "delta");
            const char *dt = jstr(delta, "type");
            if (!dt) return;
            if (strcmp(dt, "text_delta") == 0) {
                const char *txt = jstr(delta, "text");
                if (txt && txt[0]) {
                    run->streamed_text_deltas = true;
                    run->claude_pass_had_text = true;
                    emit_simple(run, EV_TEXT_DELTA, txt);
                    emit_simple(run, EV_STATUS, "Responding...");
                }
            } else if (strcmp(dt, "thinking_delta") == 0) {
                const char *th = jstr(delta, "thinking");
                if (th && th[0]) {
                    run->streamed_thinking_deltas = true;
                    emit_simple(run, EV_REASONING_DELTA, th);
                }
            } else if (strcmp(dt, "input_json_delta") == 0) {
                const char *pj = jstr(delta, "partial_json");
                if (pj && pj[0] && run->active_tool_id[0]) {
                    agent_ev *aev = calloc(1, sizeof *aev);
                    if (aev) {
                        aev->kind = EV_TOOL_INPUT_DELTA;
                        aev->tool_id = strdup(run->active_tool_id);
                        aev->text = strdup(pj);
                        push_ev(run, aev);
                    }
                }
            }
        } else if (strcmp(et, "content_block_stop") == 0) {
            emit_simple(run, EV_REASONING_DONE, NULL);
            run->active_tool_id[0] = '\0';
        }
        return;
    }

    if (strcmp(type, "assistant") == 0) {
        yyjson_val *msg = yyjson_obj_get(root, "message");
        yyjson_val *msg_usage = yyjson_is_obj(msg) ? yyjson_obj_get(msg, "usage") : NULL;
        if (yyjson_is_obj(msg_usage)) {
            int64_t ctx = ji64(msg_usage, "input_tokens")
                        + ji64(msg_usage, "cache_read_input_tokens")
                        + ji64(msg_usage, "cache_creation_input_tokens");
            if (ctx > 0) run->claude_last_ctx_tokens = ctx;
        }
        yyjson_val *content = yyjson_is_obj(msg) ? yyjson_obj_get(msg, "content") : NULL;
        if (!yyjson_is_arr(content)) return;

        size_t idx, max;
        yyjson_val *item;
        yyjson_arr_foreach(content, idx, max, item) {
            const char *it = jstr(item, "type");
            if (!it) continue;
            if (strcmp(it, "text") == 0) {
                const char *txt = jstr(item, "text");
                if (txt && txt[0] && !run->streamed_text_deltas) {
                    run->claude_pass_had_text = true;
                    emit_simple(run, EV_TEXT_DELTA, txt);
                }
            } else if (strcmp(it, "thinking") == 0) {
                const char *th = jstr(item, "thinking");
                if (th && th[0] && !run->streamed_thinking_deltas) {
                    emit_simple(run, EV_REASONING_DELTA, th);
                    emit_simple(run, EV_REASONING_DONE, NULL);
                }
            } else if (strcmp(it, "tool_use") == 0) {
                const char *tid = jstr(item, "id");
                const char *tname = jstr(item, "name");
                yyjson_val *inp = yyjson_obj_get(item, "input");
                if (tname && strcmp(tname, "TodoWrite") == 0 && yyjson_is_obj(inp)) {
                    yyjson_val *todos = yyjson_obj_get(inp, "todos");
                    if (yyjson_is_arr(todos)) {
                        mcode_plan_step steps[MCODE_MAX_PLAN_STEPS];
                        int sc = 0;
                        size_t ti, tmax;
                        yyjson_val *tv;
                        yyjson_arr_foreach(todos, ti, tmax, tv) {
                            if (sc >= MCODE_MAX_PLAN_STEPS || !yyjson_is_obj(tv)) continue;
                            const char *ct = jstr(tv, "content");
                            const char *af = jstr(tv, "activeForm");
                            const char *st = jstr(tv, "status");
                            const char *lbl = (ct && ct[0]) ? ct : af;
                            if (!lbl || !lbl[0]) continue;
                            memset(&steps[sc], 0, sizeof steps[sc]);
                            snprintf(steps[sc].title, sizeof steps[sc].title, "%s", lbl);
                            steps[sc].status = parse_plan_step_status(st);
                            if (steps[sc].status == CUI_TASK_RUNNING && af && af[0] &&
                                strcmp(af, lbl) != 0) {
                                snprintf(steps[sc].detail, sizeof steps[sc].detail, "%s", af);
                            }
                            ++sc;
                        }
                        if (sc > 0) emit_plan_update_ev(run, "Tasks", steps, sc);
                    }
                } else if (tname && strcmp(tname, "ExitPlanMode") == 0 && yyjson_is_obj(inp)) {
                    const char *pt = jstr(inp, "plan");
                    if (pt && pt[0]) emit_simple(run, EV_PLAN_SET, pt);
                }
                char detail[256] = "";
                summarize_tool_input(inp, detail, sizeof detail);
                char *inp_json = stringify_json_val(inp);
                emit_tool_start(run, tid, tname ? tname : "tool", detail, inp_json ? inp_json : "");
                free(inp_json);
                char st[160];
                if (detail[0]) snprintf(st, sizeof st, "%s: %s", tname ? tname : "tool", detail);
                else snprintf(st, sizeof st, "Running %s...", tname ? tname : "tool");
                emit_simple(run, EV_STATUS, st);
            } else if (strcmp(it, "image") == 0) {
                emit_json_image_content(run, item, "claude");
            }
        }
        /* Reset per-message streaming flags for next assistant turn within tool loop */
        run->streamed_text_deltas = false;
        run->streamed_thinking_deltas = false;
        return;
    }

    if (strcmp(type, "user") == 0) {
        yyjson_val *is_rep_v = yyjson_obj_get(root, "isReplay");
        if (yyjson_is_bool(is_rep_v) && yyjson_get_bool(is_rep_v)) {
            if (run->proto == AGENT_PROTO_CLAUDE_CTL) {
                const char *uuid = jstr(root, "uuid");
                mcode_mutex_lock(&run->mu);
                run->claude_seen_replay_support = true;
                mcode_mutex_unlock(&run->mu);
                if (uuid && uuid[0]) {
                    claude_mark_steer_started(run, uuid);
                }
            }
            return;
        }
        yyjson_val *msg = yyjson_obj_get(root, "message");
        yyjson_val *content = yyjson_is_obj(msg) ? yyjson_obj_get(msg, "content") : NULL;
        if (!yyjson_is_arr(content)) return;
        size_t idx, max;
        yyjson_val *item;
        yyjson_arr_foreach(content, idx, max, item) {
            const char *it = jstr(item, "type");
            if (!it || strcmp(it, "tool_result") != 0) continue;
            const char *tid = jstr(item, "tool_use_id");
            yyjson_val *is_err_v = yyjson_obj_get(item, "is_error");
            bool failed = yyjson_is_bool(is_err_v) && yyjson_get_bool(is_err_v);
            yyjson_val *rc = yyjson_obj_get(item, "content");
            char *out_str = NULL;
            if (yyjson_is_str(rc)) {
                out_str = strdup(yyjson_get_str(rc));
            } else if (yyjson_is_arr(rc)) {
                mcode_str joined;
                mcode_str_init(&joined);
                size_t j, jmax;
                yyjson_val *part;
                yyjson_arr_foreach(rc, j, jmax, part) {
                    const char *pt = jstr(part, "text");
                    if (pt) {
                        if (joined.len > 0) mcode_str_append_cstr(&joined, "\n");
                        mcode_str_append_cstr(&joined, pt);
                    }
                }
                out_str = joined.data ? joined.data : strdup("");
            } else if (rc) {
                out_str = stringify_json_val(rc);
            }
            emit_tool_result(run, tid, out_str ? out_str : "", failed);
            free(out_str);
            if (!failed && yyjson_is_arr(rc)) {
                size_t j, jmax;
                yyjson_val *part;
                yyjson_arr_foreach(rc, j, jmax, part) {
                    emit_json_image_content(run, part, tid);
                }
            }
        }
        return;
    }

    if (strcmp(type, "rate_limit_event") == 0) {
        yyjson_val *info = yyjson_obj_get(root, "rate_limit_info");
        if (yyjson_is_obj(info)) {
            const char *rl_type = jstr(info, "rateLimitType");
            yyjson_val *util_v = yyjson_obj_get(info, "utilization");
            int64_t resets_at = ji64(info, "resetsAt");
            if (yyjson_is_num(util_v)) {
                double u = yyjson_get_num(util_v);
                int pct = clamp_percent((int)((u <= 1.0 ? u * 100.0 : u) + 0.5));
                mcode_provider_quota q;
                memset(&q, 0, sizeof q);
                q.available = true;
                q.updated_mono = mcode_now_mono();
                q.updated_epoch = mcode_now_epoch();
                if (rl_type && (strcmp(rl_type, "seven_day") == 0 || strstr(rl_type, "7d") != NULL ||
                                strstr(rl_type, "week") != NULL)) {
                    q.secondary.available = true;
                    q.secondary.used_percent = pct;
                    q.secondary.window_mins = 10080;
                    q.secondary.resets_at = resets_at;
                } else {
                    q.primary.available = true;
                    q.primary.used_percent = pct;
                    q.primary.window_mins = 300;
                    q.primary.resets_at = resets_at;
                }
                emit_rate_limit_ev(run, &q);
            }
        }
        return;
    }

    if (strcmp(type, "result") == 0) {
        bool steer_int = false;
        bool wait_for_followup = false;
        mcode_mutex_lock(&run->mu);
        steer_int = run->steer_interrupting;
        if (run->proto == AGENT_PROTO_CLAUDE_CTL) {
            int unstarted = 0;
            for (int i = 0; i < run->claude_steer_count; ++i) {
                if (run->claude_steers[i].started) {
                    run->claude_steers[i].completed = true;
                } else if (!run->claude_steers[i].completed) {
                    ++unstarted;
                }
            }
            if (!steer_int && run->claude_seen_replay_support && unstarted > 0) {
                wait_for_followup = true;
                run->claude_waiting_steer_at = mcode_now_mono();
            } else {
                run->rpc_turn_done = true;
                run->claude_waiting_steer_at = 0.0;
            }
        }
        mcode_mutex_unlock(&run->mu);
        yyjson_val *is_err_v = yyjson_obj_get(root, "is_error");
        bool is_err = yyjson_is_bool(is_err_v) && yyjson_get_bool(is_err_v);
        const char *res_text = jstr(root, "result");
        if (is_err && res_text && res_text[0] && !steer_int) {
            emit_simple(run, EV_ERROR, res_text);
        } else if (!is_err && res_text && res_text[0] && !run->claude_pass_had_text) {
            emit_simple(run, EV_TEXT_DELTA, res_text);
        }
        run->claude_pass_had_text = false;
        run->streamed_text_deltas = false;
        run->streamed_thinking_deltas = false;
        yyjson_val *usage = yyjson_obj_get(root, "usage");
        yyjson_val *cost = yyjson_obj_get(root, "total_cost_usd");
        yyjson_val *model_usage = yyjson_obj_get(root, "modelUsage");
        if (yyjson_is_obj(usage) || yyjson_is_num(cost)) {
            int64_t in_tok = 0, out_tok = 0, cached_tok = 0, cache_create = 0, ctx_win = 0;
            if (yyjson_is_obj(usage)) {
                in_tok = ji64(usage, "input_tokens");
                out_tok = ji64(usage, "output_tokens");
                cached_tok = ji64(usage, "cache_read_input_tokens");
                cache_create = ji64(usage, "cache_creation_input_tokens");
                in_tok += cached_tok + cache_create;
            }
            if (yyjson_is_obj(model_usage)) {
                size_t idx, max;
                yyjson_val *key, *val;
                yyjson_obj_foreach(model_usage, idx, max, key, val) {
                    (void)key;
                    int64_t cw = ji64(val, "contextWindow");
                    if (cw > ctx_win) ctx_win = cw;
                }
            }
            int64_t ctx_tok = run->claude_last_ctx_tokens > 0 ? run->claude_last_ctx_tokens : in_tok;
            double usd = yyjson_is_num(cost) ? yyjson_get_num(cost) : 0.0;
            emit_usage_ev(run, in_tok, out_tok, cached_tok, ctx_tok, ctx_win, usd, false);
        }
        if (run->proto == AGENT_PROTO_CLAUDE_CTL) {
            if (wait_for_followup) {
                emit_simple(run, EV_STATUS, "Applying steer...");
            } else {
                mcode_proc_close_stdin(run->proc);
            }
        }
    }
}

typedef enum {
    PROBE_NONE = 0,
    PROBE_SEARCH,
    PROBE_FS,
    PROBE_GIT_READ,
} probe_kind;

static bool str_eq_ci_local(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static bool str_in_list(const char *s, const char *const *list, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(s, list[i]) == 0) return true;
    }
    return false;
}

/* Strip outer `/bin/zsh -lc ...` wrapper and POSIX-unquote the single script argument
 * so embedded quote sequences like `'"'!.git'"'` decode to the real shell script. */
static char *unwrap_shell_script(const char *cmd) {
    if (!cmd) return NULL;
    const char *p = cmd;
    while (*p == ' ' || *p == '\t') ++p;

    static const char *const prefixes[] = {
        "/bin/zsh -lc ", "/bin/bash -lc ", "/bin/sh -c ",
        "/bin/zsh -c ", "/bin/bash -c ",
        "zsh -lc ", "bash -lc ", "zsh -c ", "bash -c ", "sh -c "
    };
    bool wrapped = false;
    for (size_t i = 0; i < sizeof prefixes / sizeof prefixes[0]; ++i) {
        size_t plen = strlen(prefixes[i]);
        if (strncmp(p, prefixes[i], plen) == 0) {
            p += plen;
            wrapped = true;
            break;
        }
    }
    while (*p == ' ' || *p == '\t') ++p;
    if (!wrapped) return strdup(p);

    size_t len = strlen(p);
    char *out = malloc(len + 1);
    if (!out) return NULL;
    size_t w = 0;
    bool in_sq = false, in_dq = false;
    for (size_t i = 0; i < len; ++i) {
        char c = p[i];
        if (in_sq) {
            if (c == '\'') in_sq = false;
            else out[w++] = c;
        } else if (in_dq) {
            if (c == '"') {
                in_dq = false;
            } else if (c == '\\' && i + 1 < len &&
                       (p[i + 1] == '"' || p[i + 1] == '\\' ||
                        p[i + 1] == '$' || p[i + 1] == '`')) {
                out[w++] = p[++i];
            } else {
                out[w++] = c;
            }
        } else {
            if (c == '\'') {
                in_sq = true;
            } else if (c == '"') {
                in_dq = true;
            } else if (c == '\\' && i + 1 < len) {
                out[w++] = p[++i];
            } else {
                out[w++] = c;
            }
        }
    }
    out[w] = '\0';
    return out;
}

static bool next_shell_token(const char *s, size_t len, size_t *pos, char *out, size_t cap) {
    if (!s || !pos || !out || cap == 0) return false;
    size_t i = *pos;
    while (i < len && (s[i] == ' ' || s[i] == '\t')) ++i;
    if (i >= len) { *pos = i; return false; }

    size_t w = 0;
    bool in_sq = false, in_dq = false;
    bool got_any = false;
    while (i < len) {
        char c = s[i];
        if (!in_sq && !in_dq) {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
                c == ';' || c == '|' || c == '&' || c == '<' || c == '>' ||
                c == '(' || c == ')') {
                break;
            }
            if (c == '#' && !got_any) {
                i = len;
                break;
            }
            if (c == '\'') { in_sq = true; got_any = true; ++i; continue; }
            if (c == '"') { in_dq = true; got_any = true; ++i; continue; }
            if (c == '\\' && i + 1 < len) {
                ++i;
                if (w + 1 < cap) out[w++] = s[i];
                got_any = true;
                ++i;
                continue;
            }
        } else if (in_sq) {
            if (c == '\'') { in_sq = false; ++i; continue; }
        } else if (in_dq) {
            if (c == '"') { in_dq = false; ++i; continue; }
            if (c == '\\' && i + 1 < len &&
                (s[i + 1] == '"' || s[i + 1] == '\\' || s[i + 1] == '$' || s[i + 1] == '`')) {
                ++i;
            }
        }
        if (w + 1 < cap) out[w++] = s[i];
        got_any = true;
        ++i;
    }
    out[w] = '\0';
    *pos = i;
    return got_any;
}

static bool is_env_assignment(const char *tok) {
    if (!tok || (!isalpha((unsigned char)tok[0]) && tok[0] != '_')) return false;
    for (const char *p = tok + 1; *p; ++p) {
        if (*p == '=') return true;
        if (!isalnum((unsigned char)*p) && *p != '_') return false;
    }
    return false;
}

static const char *base_cmd_name(const char *tok) {
    if (!tok) return "";
    const char *slash = strrchr(tok, '/');
    return slash ? slash + 1 : tok;
}

static bool stmt_is_errexit(const char *stmt, size_t len) {
    size_t pos = 0;
    char tok[64];
    if (!next_shell_token(stmt, len, &pos, tok, sizeof tok)) return false;
    if (strcmp(tok, "set") != 0) return false;
    bool next_is_opt = false;
    while (next_shell_token(stmt, len, &pos, tok, sizeof tok)) {
        if (next_is_opt) {
            if (strcmp(tok, "errexit") == 0) return true;
            next_is_opt = false;
            continue;
        }
        if (strcmp(tok, "-o") == 0) {
            next_is_opt = true;
        } else if (tok[0] == '-' && tok[1] != '-' && tok[1] != '\0') {
            if (strchr(tok + 1, 'e') != NULL) return true;
        }
    }
    return false;
}

/* Scan statements split on unquoted `\n`, `;`, `&&`, `||`.
 * Sets *out_has_errexit if any statement enables `set -e` / `set -o errexit`,
 * and returns the last non-empty statement slice. */
static void scan_script_statements(const char *script, bool *out_has_errexit,
                                   const char **out_last_start, size_t *out_last_len) {
    if (out_has_errexit) *out_has_errexit = false;
    if (out_last_start) *out_last_start = NULL;
    if (out_last_len) *out_last_len = 0;
    if (!script) return;

    size_t n = strlen(script);
    size_t seg_start = 0;
    bool in_sq = false, in_dq = false;

    for (size_t i = 0; i <= n; ++i) {
        char c = (i < n) ? script[i] : '\0';
        if (i < n) {
            if (in_sq) {
                if (c == '\'') in_sq = false;
                continue;
            }
            if (in_dq) {
                if (c == '\\' && i + 1 < n) { ++i; continue; }
                if (c == '"') in_dq = false;
                continue;
            }
            if (c == '\\' && i + 1 < n) { ++i; continue; }
            if (c == '\'') { in_sq = true; continue; }
            if (c == '"') { in_dq = true; continue; }
            if (c == '#' && (i == seg_start || script[i - 1] == ' ' || script[i - 1] == '\t')) {
                /* End current segment before comment, then skip to newline */
                size_t s = seg_start, e = i;
                while (s < e && (script[s] == ' ' || script[s] == '\t' || script[s] == '\r')) ++s;
                while (e > s && (script[e - 1] == ' ' || script[e - 1] == '\t' || script[e - 1] == '\r')) --e;
                if (e > s) {
                    if (out_has_errexit && stmt_is_errexit(script + s, e - s)) *out_has_errexit = true;
                    if (out_last_start) *out_last_start = script + s;
                    if (out_last_len) *out_last_len = e - s;
                }
                while (i < n && script[i] != '\n') ++i;
                seg_start = i + 1;
                continue;
            }
        }

        bool is_sep = (i == n) || (c == '\n') || (c == ';') ||
                      (c == '&' && i + 1 < n && script[i + 1] == '&') ||
                      (c == '|' && i + 1 < n && script[i + 1] == '|');
        if (!is_sep) continue;

        size_t s = seg_start, e = i;
        while (s < e && (script[s] == ' ' || script[s] == '\t' || script[s] == '\r')) ++s;
        while (e > s && (script[e - 1] == ' ' || script[e - 1] == '\t' || script[e - 1] == '\r')) --e;
        if (e > s) {
            if (out_has_errexit && stmt_is_errexit(script + s, e - s)) *out_has_errexit = true;
            if (out_last_start) *out_last_start = script + s;
            if (out_last_len) *out_last_len = e - s;
        }
        if ((c == '&' || c == '|') && i + 1 < n && script[i + 1] == c) ++i;
        seg_start = i + 1;
    }
}

static bool extract_command_word(const char *seg, size_t len, size_t *pos, char *cmd_out, size_t cap) {
    char tok[128];
    while (next_shell_token(seg, len, pos, tok, sizeof tok)) {
        if (is_env_assignment(tok)) continue;
        if (strcmp(tok, "!") == 0 || strcmp(tok, "time") == 0 ||
            strcmp(tok, "builtin") == 0 || strcmp(tok, "noglob") == 0 ||
            strcmp(tok, "nocorrect") == 0 || strcmp(tok, "env") == 0) {
            continue;
        }
        snprintf(cmd_out, cap, "%s", tok);
        return true;
    }
    cmd_out[0] = '\0';
    return false;
}

static probe_kind classify_single_probe(const char *seg, size_t len) {
    size_t pos = 0;
    char raw_cmd[128];
    if (!extract_command_word(seg, len, &pos, raw_cmd, sizeof raw_cmd)) return PROBE_NONE;

    const char *cmd = base_cmd_name(raw_cmd);
    if (strcmp(cmd, "command") == 0) {
        char next[128];
        size_t saved = pos;
        while (next_shell_token(seg, len, &pos, next, sizeof next)) {
            if (next[0] == '-' && next[1] != '\0' && strcmp(next, "--") != 0) {
                if (strchr(next + 1, 'v') || strchr(next + 1, 'V')) return PROBE_SEARCH;
                continue;
            }
            if (strcmp(next, "--") == 0) {
                if (!next_shell_token(seg, len, &pos, next, sizeof next)) return PROBE_NONE;
            }
            snprintf(raw_cmd, sizeof raw_cmd, "%s", next);
            cmd = base_cmd_name(raw_cmd);
            saved = pos;
            break;
        }
        if (saved == pos && strcmp(cmd, "command") == 0) return PROBE_NONE;
    }

    static const char *const search_cmds[] = {
        "rg", "grep", "egrep", "fgrep", "ag", "ack", "fd", "fdfind",
        "diff", "cmp", "which", "where", "whereis", "type", "test", "[", "[["
    };
    if (str_in_list(cmd, search_cmds, sizeof search_cmds / sizeof search_cmds[0])) {
        return PROBE_SEARCH;
    }

    static const char *const fs_cmds[] = {
        "ls", "stat", "file", "readlink", "realpath", "find"
    };
    if (str_in_list(cmd, fs_cmds, sizeof fs_cmds / sizeof fs_cmds[0])) {
        return PROBE_FS;
    }

    if (strcmp(cmd, "git") == 0) {
        char tok[128];
        while (next_shell_token(seg, len, &pos, tok, sizeof tok)) {
            if (strcmp(tok, "-C") == 0 || strcmp(tok, "-c") == 0 ||
                strcmp(tok, "--git-dir") == 0 || strcmp(tok, "--work-tree") == 0 ||
                strcmp(tok, "--namespace") == 0 || strcmp(tok, "--super-prefix") == 0 ||
                strcmp(tok, "--config-env") == 0) {
                char skip[128];
                (void)next_shell_token(seg, len, &pos, skip, sizeof skip);
                continue;
            }
            if (tok[0] == '-') continue;

            static const char *const git_read_subcmds[] = {
                "status", "rev-parse", "branch", "log", "symbolic-ref", "show-ref",
                "describe", "remote", "ls-files", "diff", "grep", "check-ignore",
                "cat-file", "ls-tree", "rev-list", "merge-base", "name-rev",
                "for-each-ref", "shortlog", "blame"
            };
            if (str_in_list(tok, git_read_subcmds,
                            sizeof git_read_subcmds / sizeof git_read_subcmds[0])) {
                return PROBE_GIT_READ;
            }
            if (strcmp(tok, "config") == 0) {
                char opt[128];
                while (next_shell_token(seg, len, &pos, opt, sizeof opt)) {
                    if (strcmp(opt, "--get") == 0 || strcmp(opt, "--get-all") == 0 ||
                        strcmp(opt, "--get-regexp") == 0 || strcmp(opt, "--list") == 0 ||
                        strcmp(opt, "-l") == 0) {
                        return PROBE_GIT_READ;
                    }
                }
            }
            return PROBE_NONE;
        }
    }

    return PROBE_NONE;
}

static bool stage_is_readonly_filter(const char *seg, size_t len) {
    size_t pos = 0;
    char raw_cmd[128];
    if (!extract_command_word(seg, len, &pos, raw_cmd, sizeof raw_cmd)) return false;
    const char *cmd = base_cmd_name(raw_cmd);
    static const char *const filters[] = {
        "head", "tail", "sort", "uniq", "wc", "cut", "tr", "sed", "awk",
        "cat", "nl", "grep", "egrep", "fgrep", "rg", "column", "fmt", "fold",
        "tee", "less", "more"
    };
    return str_in_list(cmd, filters, sizeof filters / sizeof filters[0]);
}

static probe_kind classify_statement_probe(const char *stmt, size_t len) {
    if (!stmt || len == 0) return PROBE_NONE;
    const char *starts[16];
    size_t lens[16];
    int count = 0;

    size_t seg_start = 0;
    bool in_sq = false, in_dq = false;
    for (size_t i = 0; i <= len; ++i) {
        char c = (i < len) ? stmt[i] : '\0';
        if (i < len) {
            if (in_sq) { if (c == '\'') in_sq = false; continue; }
            if (in_dq) {
                if (c == '\\' && i + 1 < len) { ++i; continue; }
                if (c == '"') in_dq = false;
                continue;
            }
            if (c == '\\' && i + 1 < len) { ++i; continue; }
            if (c == '\'') { in_sq = true; continue; }
            if (c == '"') { in_dq = true; continue; }
        }
        bool is_pipe = (i == len) || (c == '|' && !(i + 1 < len && stmt[i + 1] == '|'));
        if (!is_pipe) continue;
        if (count < 16) {
            starts[count] = stmt + seg_start;
            lens[count] = i - seg_start;
            ++count;
        }
        seg_start = i + 1;
    }

    if (count <= 0) return PROBE_NONE;
    if (count == 1) return classify_single_probe(starts[0], lens[0]);

    probe_kind last_kind = classify_single_probe(starts[count - 1], lens[count - 1]);
    if (last_kind == PROBE_SEARCH) return PROBE_SEARCH;

    probe_kind first_kind = classify_single_probe(starts[0], lens[0]);
    if (first_kind != PROBE_NONE) {
        for (int i = 1; i < count; ++i) {
            if (!stage_is_readonly_filter(starts[i], lens[i])) return PROBE_NONE;
        }
        return first_kind;
    }
    return PROBE_NONE;
}

static bool slice_contains(const char *s, size_t len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || nlen > len) return false;
    for (size_t i = 0; i + nlen <= len; ++i) {
        if (memcmp(s + i, needle, nlen) == 0) return true;
    }
    return false;
}

static bool line_is_benign_git_fatal(const char *line, size_t len) {
    static const char *const benign_git[] = {
        "not a git repository",
        "does not have any commits yet",
        "No names found",
        "ambiguous argument",
        "unknown revision",
        "Needed a single revision",
        "not a symbolic ref",
        "not a valid object name",
        "bad default revision"
    };
    for (size_t i = 0; i < sizeof benign_git / sizeof benign_git[0]; ++i) {
        if (slice_contains(line, len, benign_git[i])) return true;
    }
    return false;
}

static bool output_has_hard_error(const char *output, probe_kind kind, int exit_code) {
    if (!output || !output[0]) return false;

    static const char *const hard_errors[] = {
        "command not found",
        "Permission denied",
        "Operation not permitted",
        "syntax error",
        "illegal option",
        "invalid option",
        "unrecognized option",
        "unknown option",
        "Segmentation fault",
        "Bus error",
        "Abort trap",
        "error:",
        "Error:",
        "error]",
        "os error "
    };
    for (size_t i = 0; i < sizeof hard_errors / sizeof hard_errors[0]; ++i) {
        if (strstr(output, hard_errors[i])) return true;
    }

    /* Inspect output line-by-line for non-benign `fatal:` or search-tool missing-path errors. */
    const char *p = output;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p) : strlen(p);
        if (slice_contains(p, llen, "fatal:") && !line_is_benign_git_fatal(p, llen)) {
            return true;
        }
        if (kind == PROBE_SEARCH && exit_code < 0 &&
            slice_contains(p, llen, "No such file or directory")) {
            static const char *const search_prefixes[] = {
                "rg:", "grep:", "egrep:", "fgrep:", "diff:", "cmp:", "fd:"
            };
            for (size_t i = 0; i < sizeof search_prefixes / sizeof search_prefixes[0]; ++i) {
                size_t plen = strlen(search_prefixes[i]);
                if (llen >= plen && memcmp(p, search_prefixes[i], plen) == 0) {
                    return true;
                }
            }
        }
        p = nl ? nl + 1 : p + llen;
    }
    return false;
}

bool mcode_command_is_benign_probe_exit(const char *cmd, const char *output, int exit_code) {
    if (!cmd || !cmd[0]) return false;
    if (exit_code == 0) return true;
    if (exit_code > 0 && exit_code != 1 && exit_code != 2 && exit_code != 128) return false;

    char *script = unwrap_shell_script(cmd);
    if (!script) return false;

    bool has_errexit = false;
    const char *last_stmt = NULL;
    size_t last_len = 0;
    scan_script_statements(script, &has_errexit, &last_stmt, &last_len);

    bool benign = false;
    if (!has_errexit && last_stmt && last_len > 0) {
        probe_kind kind = classify_statement_probe(last_stmt, last_len);
        if (kind == PROBE_SEARCH) {
            if (exit_code < 0 || exit_code == 1) {
                benign = !output_has_hard_error(output, kind, exit_code);
            }
        } else if (kind == PROBE_FS) {
            if (exit_code < 0 || exit_code == 1 || exit_code == 2) {
                benign = !output_has_hard_error(output, kind, exit_code);
            }
        } else if (kind == PROBE_GIT_READ) {
            if (exit_code == 128) {
                benign = output && line_is_benign_git_fatal(output, strlen(output)) &&
                         !output_has_hard_error(output, kind, exit_code);
            } else if (exit_code < 0 || exit_code == 1) {
                benign = !output_has_hard_error(output, kind, exit_code);
            }
        }
    }

    free(script);
    return benign;
}

static bool is_command_tool_name(const char *tool_name) {
    if (!tool_name || !tool_name[0]) return false;
    return str_eq_ci_local(tool_name, "bash") ||
           str_eq_ci_local(tool_name, "shell") ||
           str_eq_ci_local(tool_name, "sh") ||
           str_eq_ci_local(tool_name, "run_command") ||
           str_eq_ci_local(tool_name, "command_execution") ||
           str_eq_ci_local(tool_name, "execute_command");
}

bool mcode_tool_is_benign_probe_failure(const char *tool_name, const char *input,
                                        const char *output, int exit_code) {
    if (!is_command_tool_name(tool_name) || !input || !input[0]) return false;

    if (exit_code < 0 && output && strncmp(output, "Exit code ", 10) == 0) {
        char *endp = NULL;
        long parsed = strtol(output + 10, &endp, 10);
        if (endp && endp != output + 10 &&
            (*endp == '\n' || *endp == '\r' || *endp == ' ' || *endp == '\0')) {
            exit_code = (int)parsed;
        }
    }

    const char *p = input;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (*p == '{') {
        yyjson_doc *doc = yyjson_read(p, strlen(p), 0);
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            const char *jcmd = jstr(root, "command");
            if (!jcmd) jcmd = jstr(root, "cmd");
            if (!jcmd) jcmd = jstr(root, "CommandLine");
            bool res = jcmd ? mcode_command_is_benign_probe_exit(jcmd, output, exit_code) : false;
            yyjson_doc_free(doc);
            return res;
        }
    }

    return mcode_command_is_benign_probe_exit(input, output, exit_code);
}

/* ---- Shared Codex imageGeneration & imageView item handlers ---- */
static void handle_codex_image_gen_item(mcode_agent_run *run, yyjson_val *item,
                                        const char *iid, bool is_done) {
    if (!run || !yyjson_is_obj(item)) return;
    run->has_emitted_text = false;
    const char *tid = (iid && iid[0]) ? iid : "imggen";
    const char *status = jstr(item, "status");
    const char *revised = jstr(item, "revisedPrompt");
    if (!revised) revised = jstr(item, "revised_prompt");
    const char *saved_path = jstr(item, "savedPath");
    if (!saved_path) saved_path = jstr(item, "saved_path");
    const char *result_b64 = jstr(item, "result");
    yyjson_val *failure = yyjson_obj_get(item, "failure");

    if (!is_done) {
        emit_tool_start(run, tid, "image_gen", "", revised ? revised : "");
        emit_simple(run, EV_STATUS, "Generating image...");
        return;
    }

    bool failed = (failure && !yyjson_is_null(failure)) ||
                  (status && (strcmp(status, "failed") == 0 ||
                              strcmp(status, "declined") == 0 ||
                              strcmp(status, "cancelled") == 0 ||
                              strcmp(status, "canceled") == 0));

    char resolved_path[MCODE_PATH_MAX] = "";
    if (!failed) {
        if (saved_path && file_exists_nonempty(saved_path)) {
            snprintf(resolved_path, sizeof resolved_path, "%s", saved_path);
        } else if (result_b64 && result_b64[0]) {
            save_base64_image_to_disk(result_b64, "image/png", tid,
                                      resolved_path, sizeof resolved_path);
        }
    }

    emit_tool_start(run, tid, "image_gen", "", revised ? revised : "");
    if (failed) {
        const char *ftype = yyjson_is_obj(failure) ? jstr(failure, "type") : NULL;
        char *fjson = (!ftype && failure && !yyjson_is_null(failure))
            ? stringify_json_val(failure)
            : NULL;
        const char *err_msg = (ftype && strcmp(ftype, "usageLimitExceeded") == 0)
            ? "Image generation usage limit exceeded."
            : (fjson && fjson[0] ? fjson : "Image generation failed.");
        emit_tool_result(run, tid, err_msg, true);
        free(fjson);
        return;
    }

    emit_tool_result(run, tid, resolved_path[0] ? resolved_path : "Image generated.", false);
    if (resolved_path[0]) {
        emit_image_ev(run, resolved_path, "Generated image");
    }
}

static void handle_codex_image_view_item(mcode_agent_run *run, yyjson_val *item,
                                         const char *iid, bool is_done) {
    if (!run || !yyjson_is_obj(item)) return;
    run->has_emitted_text = false;
    const char *tid = (iid && iid[0]) ? iid : "imgview";
    const char *path = jstr(item, "path");
    emit_tool_start(run, tid, "view_image", path ? path : "", path ? path : "");
    if (!is_done) {
        emit_simple(run, EV_STATUS, "Viewing image...");
    } else {
        emit_tool_result(run, tid, path ? path : "", false);
        if (path && file_exists_nonempty(path)) {
            emit_image_ev(run, path, "");
        }
    }
}

/* ---- Codex `app-server` JSON-RPC parser & handshake ---- */
static void codex_rpc_send_initialize(mcode_agent_run *run) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", 1);
    yyjson_mut_obj_add_str(doc, root, "method", "initialize");
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    yyjson_mut_val *ci = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, ci, "name", "mcode");
    yyjson_mut_obj_add_str(doc, ci, "version", "0.1.0");
    yyjson_mut_obj_add_val(doc, params, "clientInfo", ci);
    yyjson_mut_val *caps = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, caps, "experimentalApi", true);
    yyjson_mut_obj_add_val(doc, params, "capabilities", caps);
    yyjson_mut_obj_add_val(doc, root, "params", params);
    send_json_doc(run->proc, doc);
    yyjson_mut_doc_free(doc);
}

static const char *codex_approval_policy(mcode_permission_mode mode) {
    if (mode == MCODE_PERM_FULL_ACCESS) return "never";
    if (mode == MCODE_PERM_SUPERVISED) return "untrusted";
    /* Auto-edits and Plan mode use "on-request" (Plan mode is already OS-sandboxed read-only). */
    return "on-request";
}

static void codex_append_prompt_inputs(yyjson_mut_doc *doc, yyjson_mut_val *inp,
                                       const char *text,
                                       const char *const *images, int image_count,
                                       const char *workdir,
                                       const char *skill_name, const char *skill_path) {
    char (*img_paths)[MCODE_PATH_MAX] = calloc((size_t)MCODE_MAX_PROMPT_IMAGES, sizeof *img_paths);
    int img_count = img_paths
        ? collect_prompt_local_images(text, images, image_count, workdir,
                                      img_paths, MCODE_MAX_PROMPT_IMAGES)
        : 0;
    if (skill_name && skill_name[0] && skill_path && skill_path[0]) {
        yyjson_mut_val *sk = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, sk, "type", "skill");
        yyjson_mut_obj_add_strcpy(doc, sk, "name", skill_name);
        yyjson_mut_obj_add_strcpy(doc, sk, "path", skill_path);
        yyjson_mut_arr_append(inp, sk);
    }
    for (int i = 0; i < img_count; ++i) {
        yyjson_mut_val *im = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, im, "type", "localImage");
        yyjson_mut_obj_add_strcpy(doc, im, "path", img_paths[i]);
        yyjson_mut_arr_append(inp, im);
    }
    free(img_paths);
    if ((text && text[0]) || img_count == 0) {
        yyjson_mut_val *part = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, part, "type", "text");
        yyjson_mut_obj_add_strcpy(doc, part, "text", text ? text : "");
        yyjson_mut_arr_append(inp, part);
    }
}

typedef enum {
    CODEX_OPEN_START = 0,
    CODEX_OPEN_RESUME,
    CODEX_OPEN_FORK,
} codex_open_mode;

static void codex_rpc_send_thread_open(mcode_agent_run *run, codex_open_mode mode, int rpc_id) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", rpc_id);
    const char *method = (mode == CODEX_OPEN_FORK)   ? "thread/fork"
                       : (mode == CODEX_OPEN_RESUME) ? "thread/resume"
                                                     : "thread/start";
    yyjson_mut_obj_add_str(doc, root, "method", method);
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    if (mode == CODEX_OPEN_RESUME || mode == CODEX_OPEN_FORK) {
        yyjson_mut_obj_add_strcpy(doc, params, "threadId", run->init_session_id);
    }
    if (mode == CODEX_OPEN_FORK && run->init_fork_last_turn_id[0]) {
        yyjson_mut_obj_add_strcpy(doc, params, "lastTurnId", run->init_fork_last_turn_id);
    }
    if (run->init_cwd[0]) {
        yyjson_mut_obj_add_strcpy(doc, params, "cwd", run->init_cwd);
    }
    yyjson_mut_obj_add_str(doc, params, "approvalPolicy", codex_approval_policy(run->init_perm_mode));
    const char *sandbox = (run->init_perm_mode == MCODE_PERM_FULL_ACCESS) ? "danger-full-access"
                        : (run->init_perm_mode == MCODE_PERM_PLAN) ? "read-only"
                        : "workspace-write";
    yyjson_mut_obj_add_str(doc, params, "sandbox", sandbox);
    if (run->init_model[0]) {
        yyjson_mut_obj_add_strcpy(doc, params, "model", run->init_model);
    }
    if (run->init_speed == MCODE_SPEED_FAST) {
        yyjson_mut_obj_add_str(doc, params, "serviceTier", "fast");
    } else if (run->init_speed == MCODE_SPEED_STANDARD) {
        yyjson_mut_obj_add_str(doc, params, "serviceTier", "default");
    }
    yyjson_mut_obj_add_val(doc, root, "params", params);
    send_json_doc(run->proc, doc);
    yyjson_mut_doc_free(doc);
}

static void codex_rpc_send_thread_revert(mcode_agent_run *run, int rpc_id) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", rpc_id);
    yyjson_mut_obj_add_str(doc, root, "method", "thread/revert");
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, params, "threadId", run->active_session_id);
    yyjson_mut_obj_add_strcpy(doc, params, "beforeTurnId", run->init_revert_before_turn_id);
    yyjson_mut_obj_add_val(doc, root, "params", params);
    send_json_doc(run->proc, doc);
    yyjson_mut_doc_free(doc);
}

static void agent_run_activate_fallback_prompt(mcode_agent_run *run) {
    if (!run || !run->fallback_prompt) return;
    free(run->init_prompt);
    run->init_prompt = run->fallback_prompt;
    run->fallback_prompt = NULL;
}

static bool is_git_sha_token(const char *s, size_t len) {
    if (!s || len < 7 || len > 40) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (!isxdigit(c)) return false;
    }
    return true;
}

static yyjson_mut_val *build_codex_review_target(yyjson_mut_doc *doc, const char *raw_arg) {
    yyjson_mut_val *target = yyjson_mut_obj(doc);
    const char *s = raw_arg ? raw_arg : "";
    while (*s && isspace((unsigned char)*s)) ++s;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) --len;
    if (len == 0) {
        yyjson_mut_obj_add_str(doc, target, "type", "uncommittedChanges");
        return target;
    }

    const char *val = NULL;
    size_t vlen = 0;
    if ((len > 5 && ag_starts_with_icase(s, "base ") ) ||
        (len > 7 && ag_starts_with_icase(s, "branch "))) {
        val = strchr(s, ' ');
        while (val && *val && isspace((unsigned char)*val)) ++val;
        vlen = val ? (size_t)((s + len) - val) : 0;
        if (vlen > 0) {
            yyjson_mut_obj_add_str(doc, target, "type", "baseBranch");
            yyjson_mut_obj_add_strncpy(doc, target, "branch", val, vlen);
            return target;
        }
    }
    if (len > 7 && ag_starts_with_icase(s, "commit ")) {
        val = s + 7;
        while (val < s + len && isspace((unsigned char)*val)) ++val;
        vlen = (size_t)((s + len) - val);
        if (vlen > 0) {
            yyjson_mut_obj_add_str(doc, target, "type", "commit");
            yyjson_mut_obj_add_strncpy(doc, target, "sha", val, vlen);
            return target;
        }
    }
    if (is_git_sha_token(s, len)) {
        yyjson_mut_obj_add_str(doc, target, "type", "commit");
        yyjson_mut_obj_add_strncpy(doc, target, "sha", s, len);
        return target;
    }

    yyjson_mut_obj_add_str(doc, target, "type", "custom");
    yyjson_mut_obj_add_strncpy(doc, target, "instructions", s, len);
    return target;
}

static void codex_rpc_send_turn_start(mcode_agent_run *run) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", 3);
    yyjson_mut_val *params = yyjson_mut_obj(doc);

    if (run->codex_action == CODEX_ACT_REVIEW) {
        yyjson_mut_obj_add_str(doc, root, "method", "review/start");
        yyjson_mut_obj_add_strcpy(doc, params, "threadId", run->active_session_id);
        yyjson_mut_obj_add_str(doc, params, "delivery", "inline");
        yyjson_mut_obj_add_val(doc, params, "target",
                               build_codex_review_target(doc, run->codex_action_arg));
        emit_simple(run, EV_STATUS, "Starting code review...");
    } else if (run->codex_action == CODEX_ACT_COMPACT) {
        yyjson_mut_obj_add_str(doc, root, "method", "thread/compact/start");
        yyjson_mut_obj_add_strcpy(doc, params, "threadId", run->active_session_id);
        emit_simple(run, EV_STATUS, "Compacting context...");
    } else if (run->codex_action == CODEX_ACT_GOAL_GET) {
        yyjson_mut_obj_add_str(doc, root, "method", "thread/goal/get");
        yyjson_mut_obj_add_strcpy(doc, params, "threadId", run->active_session_id);
        emit_simple(run, EV_STATUS, "Checking thread goal...");
    } else if (run->codex_action == CODEX_ACT_GOAL_SET) {
        yyjson_mut_obj_add_str(doc, root, "method", "thread/goal/set");
        yyjson_mut_obj_add_strcpy(doc, params, "threadId", run->active_session_id);
        yyjson_mut_obj_add_strcpy(doc, params, "objective",
                                  run->codex_action_arg ? run->codex_action_arg : "");
        yyjson_mut_obj_add_str(doc, params, "status", "active");
        yyjson_mut_obj_add_str(doc, params, "origin", "user");
        emit_simple(run, EV_STATUS, "Updating thread goal...");
    } else if (run->codex_action == CODEX_ACT_GOAL_CLEAR) {
        yyjson_mut_obj_add_str(doc, root, "method", "thread/goal/clear");
        yyjson_mut_obj_add_strcpy(doc, params, "threadId", run->active_session_id);
        yyjson_mut_obj_add_str(doc, params, "origin", "user");
        emit_simple(run, EV_STATUS, "Clearing thread goal...");
    } else if (run->codex_action == CODEX_ACT_SHELL) {
        yyjson_mut_obj_add_str(doc, root, "method", "thread/shellCommand");
        yyjson_mut_obj_add_strcpy(doc, params, "threadId", run->active_session_id);
        yyjson_mut_obj_add_strcpy(doc, params, "command",
                                  run->codex_action_arg ? run->codex_action_arg : "");
        emit_simple(run, EV_STATUS, "Running shell command...");
    } else if (run->codex_action == CODEX_ACT_MCP_LIST) {
        yyjson_mut_obj_add_str(doc, root, "method", "mcpServerStatus/list");
        yyjson_mut_obj_add_str(doc, params, "detail", "toolsAndAuthOnly");
        emit_simple(run, EV_STATUS, "Listing MCP servers...");
    } else {
        yyjson_mut_obj_add_str(doc, root, "method", "turn/start");
        yyjson_mut_obj_add_strcpy(doc, params, "threadId", run->active_session_id);
        yyjson_mut_val *inp = yyjson_mut_arr(doc);
        codex_append_prompt_inputs(doc, inp, run->init_prompt ? run->init_prompt : "",
                                   (const char *const *)run->init_images.items,
                                   run->init_images.count, run->init_cwd,
                                   run->init_skill_name, run->init_skill_path);
        yyjson_mut_obj_add_val(doc, params, "input", inp);
        if (run->init_cwd[0]) {
            yyjson_mut_obj_add_strcpy(doc, params, "cwd", run->init_cwd);
        }
        yyjson_mut_obj_add_str(doc, params, "approvalPolicy", codex_approval_policy(run->init_perm_mode));
        if (run->init_perm_mode == MCODE_PERM_FULL_ACCESS) {
            yyjson_mut_val *sp = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, sp, "type", "dangerFullAccess");
            yyjson_mut_obj_add_val(doc, params, "sandboxPolicy", sp);
        } else if (run->init_perm_mode == MCODE_PERM_PLAN) {
            yyjson_mut_val *sp = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, sp, "type", "readOnly");
            yyjson_mut_obj_add_val(doc, params, "sandboxPolicy", sp);
        }
        if (run->init_model[0]) {
            yyjson_mut_obj_add_strcpy(doc, params, "model", run->init_model);
        }
        if (run->init_effort[0]) {
            yyjson_mut_obj_add_strcpy(doc, params, "effort", run->init_effort);
        }
        const char *cm_model = run->init_model[0] ? run->init_model : run->resolved_model;
        if (cm_model && cm_model[0]) {
            yyjson_mut_val *cm = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, cm, "mode",
                                   run->init_perm_mode == MCODE_PERM_PLAN ? "plan" : "default");
            yyjson_mut_val *cset = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, cset, "model", cm_model);
            if (run->init_effort[0]) {
                yyjson_mut_obj_add_strcpy(doc, cset, "reasoning_effort", run->init_effort);
            } else {
                yyjson_mut_obj_add_null(doc, cset, "reasoning_effort");
            }
            yyjson_mut_obj_add_null(doc, cset, "developer_instructions");
            yyjson_mut_obj_add_val(doc, cm, "settings", cset);
            yyjson_mut_obj_add_val(doc, params, "collaborationMode", cm);
        }
        if (run->init_speed == MCODE_SPEED_FAST) {
            yyjson_mut_obj_add_str(doc, params, "serviceTier", "fast");
        } else if (run->init_speed == MCODE_SPEED_STANDARD) {
            yyjson_mut_obj_add_str(doc, params, "serviceTier", "default");
        }
    }
    yyjson_mut_obj_add_val(doc, root, "params", params);
    mcode_mutex_lock(&run->mu);
    run->rpc_prompt_sent = true;
    mcode_mutex_unlock(&run->mu);
    send_json_doc_run(run, doc);
    yyjson_mut_doc_free(doc);
}

static bool codex_rpc_send_turn_steer(mcode_agent_run *run, const char *session_id,
                                      const char *turn_id, const char *message,
                                      const char *raw_message,
                                      const char *const *images, int image_count,
                                      const char *skill_name, const char *skill_path,
                                      bool *out_already_flushed) {
    if (out_already_flushed) *out_already_flushed = false;
    bool has_text = (message && message[0]);
    bool has_imgs = (images && image_count > 0);
    if (!run || !run->proc || !session_id || !session_id[0] ||
        !turn_id || !turn_id[0] || (!has_text && !has_imgs)) {
        return false;
    }

    int64_t rpc_id = 0;
    bool tracked = false;
    mcode_mutex_lock(&run->mu);
    if (run->inflight_steer_count >= 16) {
        mcode_mutex_unlock(&run->mu);
        return false;
    }
    if (run->next_rpc_id < 100) run->next_rpc_id = 100;
    rpc_id = run->next_rpc_id++;
    char *copy = strdup(message ? message : "");
    char *raw_copy = (raw_message && raw_message[0]) ? strdup(raw_message) : NULL;
    if (copy) {
        int idx = run->inflight_steer_count++;
        run->inflight_steer_ids[idx] = rpc_id;
        memset(&run->inflight_steers[idx], 0, sizeof run->inflight_steers[idx]);
        run->inflight_steers[idx].text = copy;
        run->inflight_steers[idx].raw_text = raw_copy;
        if (skill_name && skill_name[0]) {
            snprintf(run->inflight_steers[idx].skill_name,
                     sizeof run->inflight_steers[idx].skill_name, "%s", skill_name);
        }
        if (skill_path && skill_path[0]) {
            snprintf(run->inflight_steers[idx].skill_path,
                     sizeof run->inflight_steers[idx].skill_path, "%s", skill_path);
        }
        mcode_image_list_init(&run->inflight_steers[idx].images);
        if (has_imgs) {
            mcode_image_list_append_from(&run->inflight_steers[idx].images, images, image_count);
        }
        tracked = true;
    } else {
        free(raw_copy);
    }
    mcode_mutex_unlock(&run->mu);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        if (tracked) {
            mcode_mutex_lock(&run->mu);
            bool removed = false;
            for (int i = 0; i < run->inflight_steer_count; ++i) {
                if (run->inflight_steer_ids[i] == rpc_id) {
                    steer_payload_free(&run->inflight_steers[i]);
                    for (int j = i + 1; j < run->inflight_steer_count; ++j) {
                        run->inflight_steer_ids[j - 1] = run->inflight_steer_ids[j];
                        run->inflight_steers[j - 1] = run->inflight_steers[j];
                    }
                    run->inflight_steer_count--;
                    removed = true;
                    break;
                }
            }
            mcode_mutex_unlock(&run->mu);
            if (!removed && out_already_flushed) *out_already_flushed = true;
        }
        return false;
    }

    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_sint(doc, root, "id", rpc_id);
    yyjson_mut_obj_add_str(doc, root, "method", "turn/steer");
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, params, "threadId", session_id);
    yyjson_mut_obj_add_strcpy(doc, params, "expectedTurnId", turn_id);
    yyjson_mut_val *inp = yyjson_mut_arr(doc);
    codex_append_prompt_inputs(doc, inp, message ? message : "", images, image_count, run->init_cwd,
                               skill_name, skill_path);
    yyjson_mut_obj_add_val(doc, params, "input", inp);
    yyjson_mut_obj_add_val(doc, root, "params", params);
    bool ok = send_json_doc_run(run, doc);
    yyjson_mut_doc_free(doc);

    if (!ok && tracked) {
        mcode_mutex_lock(&run->mu);
        bool removed = false;
        for (int i = 0; i < run->inflight_steer_count; ++i) {
            if (run->inflight_steer_ids[i] == rpc_id) {
                steer_payload_free(&run->inflight_steers[i]);
                for (int j = i + 1; j < run->inflight_steer_count; ++j) {
                    run->inflight_steer_ids[j - 1] = run->inflight_steer_ids[j];
                    run->inflight_steers[j - 1] = run->inflight_steers[j];
                }
                run->inflight_steer_count--;
                removed = true;
                break;
            }
        }
        mcode_mutex_unlock(&run->mu);
        if (!removed && out_already_flushed) *out_already_flushed = true;
    }
    return ok;
}

static bool codex_rpc_send_turn_interrupt(mcode_agent_run *run) {
    if (!run || !run->proc) return false;
    char sid[MCODE_SESSION_MAX] = "";
    char tid[128] = "";
    int64_t rpc_id = 0;
    mcode_mutex_lock(&run->mu);
    snprintf(sid, sizeof sid, "%s", run->active_session_id);
    snprintf(tid, sizeof tid, "%s", run->active_turn_id);
    if (run->next_rpc_id < 100) run->next_rpc_id = 100;
    rpc_id = run->next_rpc_id++;
    mcode_mutex_unlock(&run->mu);
    if (!sid[0] || !tid[0]) return false;

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_sint(doc, root, "id", rpc_id);
    yyjson_mut_obj_add_str(doc, root, "method", "turn/interrupt");
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, params, "threadId", sid);
    yyjson_mut_obj_add_strcpy(doc, params, "turnId", tid);
    yyjson_mut_obj_add_val(doc, root, "params", params);
    bool ok = send_json_doc_run(run, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

static void codex_rpc_set_active_turn(mcode_agent_run *run, const char *turn_id) {
    if (!run || !turn_id || !turn_id[0]) return;
    char sid[MCODE_SESSION_MAX] = "";
    agent_steer_payload *queued = NULL;
    int queued_n = 0;

    mcode_mutex_lock(&run->mu);
    snprintf(run->active_turn_id, sizeof run->active_turn_id, "%s", turn_id);
    snprintf(sid, sizeof sid, "%s", run->active_session_id);
    if (run->pending_live_steer_count > 0) {
        queued = run->pending_live_steers;
        queued_n = run->pending_live_steer_count;
        run->pending_live_steers = NULL;
        run->pending_live_steer_count = 0;
        run->pending_live_steer_cap = 0;
    }
    mcode_mutex_unlock(&run->mu);
    emit_simple(run, EV_TURN_ID, turn_id);

    for (int i = 0; i < queued_n; ++i) {
        if ((queued[i].text && queued[i].text[0]) || queued[i].images.count > 0) {
            bool already_flushed = false;
            if (!codex_rpc_send_turn_steer(run, sid, turn_id, queued[i].text,
                                           queued[i].raw_text,
                                           (const char *const *)queued[i].images.items,
                                           queued[i].images.count,
                                           queued[i].skill_name, queued[i].skill_path,
                                           &already_flushed) && !already_flushed) {
                emit_steer_rejected(run, steer_payload_fallback_text(&queued[i]), &queued[i].images);
            }
        }
        steer_payload_free(&queued[i]);
    }
    free(queued);
}

static void flush_unsent_live_steers(mcode_agent_run *run) {
    if (!run) return;
    agent_steer_payload *queued = NULL;
    int queued_n = 0;
    agent_steer_payload unacked[16];
    int unacked_n = 0;
    claude_live_steer *cl_steers = NULL;
    int cl_n = 0;
    bool cl_can_reject = false;
    bool user_stopped = false;

    mcode_mutex_lock(&run->mu);
    user_stopped = run->stop_requested;
    if (run->pending_live_steer_count > 0) {
        queued = run->pending_live_steers;
        queued_n = run->pending_live_steer_count;
        run->pending_live_steers = NULL;
        run->pending_live_steer_count = 0;
        run->pending_live_steer_cap = 0;
    }
    for (int i = 0; i < run->inflight_steer_count && unacked_n < 16; ++i) {
        unacked[unacked_n++] = run->inflight_steers[i];
        memset(&run->inflight_steers[i], 0, sizeof run->inflight_steers[i]);
    }
    run->inflight_steer_count = 0;
    if (run->claude_steer_count > 0) {
        cl_steers = run->claude_steers;
        cl_n = run->claude_steer_count;
        cl_can_reject = (run->claude_seen_replay_support || !run->rpc_turn_done);
        run->claude_steers = NULL;
        run->claude_steer_count = 0;
        run->claude_steer_cap = 0;
    }
    mcode_mutex_unlock(&run->mu);

    for (int i = 0; i < unacked_n; ++i) {
        const char *fb = steer_payload_fallback_text(&unacked[i]);
        if (!user_stopped && (fb[0] || unacked[i].images.count > 0)) {
            emit_steer_rejected(run, fb, &unacked[i].images);
        }
        steer_payload_free(&unacked[i]);
    }
    for (int i = 0; i < queued_n; ++i) {
        const char *fb = steer_payload_fallback_text(&queued[i]);
        if (!user_stopped && (fb[0] || queued[i].images.count > 0)) {
            emit_steer_rejected(run, fb, &queued[i].images);
        }
        steer_payload_free(&queued[i]);
    }
    free(queued);
    for (int i = 0; i < cl_n; ++i) {
        if (!user_stopped && cl_can_reject &&
            !cl_steers[i].started && !cl_steers[i].completed &&
            ((cl_steers[i].text && cl_steers[i].text[0]) || cl_steers[i].images.count > 0)) {
            emit_steer_rejected(run, cl_steers[i].text, &cl_steers[i].images);
        }
        free(cl_steers[i].text);
        mcode_image_list_free(&cl_steers[i].images);
    }
    free(cl_steers);
}

static void codex_rpc_finish_turn(mcode_agent_run *run) {
    flush_unsent_live_steers(run);
    if (!run->codex_emitted_live_usage &&
        (run->codex_turn_in_tokens > 0 || run->codex_turn_out_tokens > 0)) {
        emit_usage_ev(run, run->codex_turn_in_tokens, run->codex_turn_out_tokens,
                      run->codex_turn_cached_tokens, run->codex_last_ctx_tokens,
                      run->codex_ctx_window, 0.0, true);
    }
    mcode_mutex_lock(&run->mu);
    run->rpc_turn_done = true;
    approval_queue_clear_locked(run);
    bool had_blocking_q = run->question_pending;
    run->question_pending = false;
    mcode_mutex_unlock(&run->mu);
    emit_simple(run, EV_APPROVAL_CLEAR, NULL);
    if (had_blocking_q) {
        emit_simple(run, EV_QUESTION_CLEAR, NULL);
    }
    mcode_proc_stop(run->proc);
}

static void parse_codex_rpc_json(mcode_agent_run *run, yyjson_val *root) {
    const char *method = jstr(root, "method");
    yyjson_val *id_val = yyjson_obj_get(root, "id");

    /* Responses to our outgoing JSON-RPC requests */
    if (!method && id_val && yyjson_is_int(id_val)) {
        int64_t rid = yyjson_get_sint(id_val);
        yyjson_val *err_v = yyjson_obj_get(root, "error");
        yyjson_val *res_v = yyjson_obj_get(root, "result");

        if (rid == 1) {
            if (err_v) {
                const char *emsg = jstr(err_v, "message");
                emit_simple(run, EV_ERROR, emsg ? emsg : "Codex app-server initialize failed.");
                codex_rpc_finish_turn(run);
                return;
            }
            yyjson_mut_doc *ndoc = yyjson_mut_doc_new(NULL);
            if (ndoc) {
                yyjson_mut_val *nroot = yyjson_mut_obj(ndoc);
                yyjson_mut_doc_set_root(ndoc, nroot);
                yyjson_mut_obj_add_str(ndoc, nroot, "jsonrpc", "2.0");
                yyjson_mut_obj_add_str(ndoc, nroot, "method", "initialized");
                send_json_doc(run->proc, ndoc);
                yyjson_mut_doc_free(ndoc);
            }
            if (run->codex_action == CODEX_ACT_MCP_LIST) {
                codex_rpc_send_turn_start(run);
            } else {
                codex_open_mode mode = CODEX_OPEN_START;
                if (run->init_session_id[0]) {
                    mode = run->init_fork_session ? CODEX_OPEN_FORK : CODEX_OPEN_RESUME;
                }
                codex_rpc_send_thread_open(run, mode, 2);
            }
            return;
        }

        if (rid == 2 || rid == 20) {
            if (err_v) {
                if (rid == 2 && run->init_session_id[0]) {
                    /* Stale/unknown session ID or unsupported fork: start a fresh thread cleanly */
                    run->init_session_id[0] = '\0';
                    run->init_fork_session = false;
                    run->init_fork_last_turn_id[0] = '\0';
                    run->init_revert_before_turn_id[0] = '\0';
                    agent_run_activate_fallback_prompt(run);
                    emit_simple(run, EV_SESSION_REVERTED, NULL);
                    codex_rpc_send_thread_open(run, CODEX_OPEN_START, 20);
                    return;
                }
                const char *emsg = jstr(err_v, "message");
                emit_simple(run, EV_ERROR, emsg ? emsg : "Codex failed to open thread.");
                codex_rpc_finish_turn(run);
                return;
            }
            yyjson_val *thr = yyjson_is_obj(res_v) ? yyjson_obj_get(res_v, "thread") : NULL;
            const char *tid = jstr(thr, "id");
            const char *rmodel = jstr(res_v, "model");
            if (rmodel && rmodel[0]) {
                snprintf(run->resolved_model, sizeof run->resolved_model, "%s", rmodel);
            }
            if (tid && tid[0]) {
                mcode_mutex_lock(&run->mu);
                snprintf(run->active_session_id, sizeof run->active_session_id, "%s", tid);
                mcode_mutex_unlock(&run->mu);
                emit_simple(run, EV_SESSION, tid);
                if (rid == 2 && run->init_revert_before_turn_id[0]) {
                    codex_rpc_send_thread_revert(run, 25);
                } else {
                    codex_rpc_send_turn_start(run);
                }
            } else {
                emit_simple(run, EV_ERROR, "Codex did not return a thread ID.");
                codex_rpc_finish_turn(run);
            }
            return;
        }

        if (rid == 25) {
            run->init_revert_before_turn_id[0] = '\0';
            emit_simple(run, EV_SESSION_REVERTED, NULL);
            if (err_v) {
                /* Native thread/revert failed (e.g. legacy rollout): fall back to fresh thread with prior context */
                run->init_session_id[0] = '\0';
                agent_run_activate_fallback_prompt(run);
                codex_rpc_send_thread_open(run, CODEX_OPEN_START, 20);
                return;
            }
            codex_rpc_send_turn_start(run);
            return;
        }

        if (rid == 3) {
            if (err_v) {
                const char *emsg = jstr(err_v, "message");
                emit_simple(run, EV_ERROR, emsg ? emsg : "Codex request failed.");
                codex_rpc_finish_turn(run);
                return;
            }
            if (run->codex_action == CODEX_ACT_GOAL_GET) {
                yyjson_val *goal = yyjson_is_obj(res_v) ? yyjson_obj_get(res_v, "goal") : NULL;
                const char *obj = yyjson_is_obj(goal) ? jstr(goal, "objective") : NULL;
                const char *st = yyjson_is_obj(goal) ? jstr(goal, "status") : NULL;
                if (obj && obj[0]) {
                    mcode_str msg;
                    mcode_str_init(&msg);
                    mcode_str_append_cstr(&msg, "**Thread Goal**");
                    if (st && st[0]) {
                        mcode_str_append_cstr(&msg, " (`");
                        mcode_str_append_cstr(&msg, st);
                        mcode_str_append_cstr(&msg, "`)");
                    }
                    mcode_str_append_cstr(&msg, "\n\n");
                    mcode_str_append_cstr(&msg, obj);
                    emit_simple(run, EV_TEXT_DELTA, mcode_str_cstr(&msg));
                    mcode_str_free(&msg);
                } else {
                    emit_simple(run, EV_TEXT_DELTA,
                                "No goal is set for this thread. Use `/goal <objective>` to set one.");
                }
                codex_rpc_finish_turn(run);
                return;
            }
            if (run->codex_action == CODEX_ACT_GOAL_SET) {
                yyjson_val *goal = yyjson_is_obj(res_v) ? yyjson_obj_get(res_v, "goal") : NULL;
                const char *obj = yyjson_is_obj(goal) ? jstr(goal, "objective") : NULL;
                if (!obj || !obj[0]) obj = run->codex_action_arg ? run->codex_action_arg : "";
                emit_notice_ev(run, "Thread goal updated", CUI_TONE_INFO);
                mcode_str msg;
                mcode_str_init(&msg);
                mcode_str_append_cstr(&msg, "**Thread Goal** (`active`)\n\n");
                mcode_str_append_cstr(&msg, obj);
                emit_simple(run, EV_TEXT_DELTA, mcode_str_cstr(&msg));
                mcode_str_free(&msg);
                codex_rpc_finish_turn(run);
                return;
            }
            if (run->codex_action == CODEX_ACT_GOAL_CLEAR) {
                emit_notice_ev(run, "Thread goal cleared", CUI_TONE_NEUTRAL);
                codex_rpc_finish_turn(run);
                return;
            }
            if (run->codex_action == CODEX_ACT_MCP_LIST) {
                yyjson_val *data = yyjson_is_obj(res_v) ? yyjson_obj_get(res_v, "data") : NULL;
                mcode_str out;
                mcode_str_init(&out);
                if (!yyjson_is_arr(data) || yyjson_arr_size(data) == 0) {
                    mcode_str_append_cstr(&out, "No MCP servers configured.");
                } else {
                    mcode_str_append_cstr(&out, "### Configured MCP Servers\n\n");
                    size_t idx, max;
                    yyjson_val *srv;
                    yyjson_arr_foreach(data, idx, max, srv) {
                        if (!yyjson_is_obj(srv)) continue;
                        const char *name = jstr(srv, "name");
                        if (!name || !name[0]) continue;
                        const char *rstat = jstr(srv, "runtimeStatus");
                        const char *auth = jstr(srv, "authStatus");
                        const char *terr = jstr(srv, "toolsError");
                        yyjson_val *tools = yyjson_obj_get(srv, "tools");
                        size_t ntools = yyjson_is_obj(tools) ? yyjson_obj_size(tools) : 0;

                        mcode_str_append_cstr(&out, "- **");
                        mcode_str_append_cstr(&out, name);
                        mcode_str_append_cstr(&out, "**");
                        if (rstat && rstat[0]) {
                            mcode_str_append_cstr(&out, " — ");
                            mcode_str_append_cstr(&out, rstat);
                        }
                        if (auth && auth[0] && strcmp(auth, "unsupported") != 0 &&
                            strcmp(auth, "unknown") != 0) {
                            mcode_str_append_cstr(&out, " (auth: ");
                            mcode_str_append_cstr(&out, auth);
                            mcode_str_append_cstr(&out, ")");
                        }
                        char tbuf[48];
                        snprintf(tbuf, sizeof tbuf, " · %zu %s",
                                 ntools, ntools == 1 ? "tool" : "tools");
                        mcode_str_append_cstr(&out, tbuf);
                        if (terr && terr[0]) {
                            mcode_str_append_cstr(&out, " · error: ");
                            mcode_str_append_cstr(&out, terr);
                        } else if (ntools > 0 && ntools <= 6) {
                            mcode_str_append_cstr(&out, " (`");
                            size_t ti, tmax;
                            yyjson_val *tk, *tv;
                            bool first = true;
                            yyjson_obj_foreach(tools, ti, tmax, tk, tv) {
                                (void)tv;
                                const char *tname = yyjson_get_str(tk);
                                if (!tname || !tname[0]) continue;
                                if (!first) mcode_str_append_cstr(&out, "`, `");
                                mcode_str_append_cstr(&out, tname);
                                first = false;
                            }
                            mcode_str_append_cstr(&out, "`)");
                        }
                        mcode_str_append_cstr(&out, "\n");
                    }
                }
                emit_simple(run, EV_TEXT_DELTA, mcode_str_cstr(&out));
                mcode_str_free(&out);
                codex_rpc_finish_turn(run);
                return;
            }
            yyjson_val *turn = yyjson_is_obj(res_v) ? yyjson_obj_get(res_v, "turn") : NULL;
            const char *turn_id = jstr(turn, "id");
            if (turn_id && turn_id[0]) {
                codex_rpc_set_active_turn(run, turn_id);
            }
            return;
        }

        /* Check if this response matches an in-flight `turn/steer` request */
        agent_steer_payload steer_pay = { 0 };
        bool matched_steer = false;
        mcode_mutex_lock(&run->mu);
        for (int i = 0; i < run->inflight_steer_count; ++i) {
            if (run->inflight_steer_ids[i] == rid) {
                matched_steer = true;
                steer_pay = run->inflight_steers[i];
                for (int j = i + 1; j < run->inflight_steer_count; ++j) {
                    run->inflight_steer_ids[j - 1] = run->inflight_steer_ids[j];
                    run->inflight_steers[j - 1] = run->inflight_steers[j];
                }
                run->inflight_steer_count--;
                break;
            }
        }
        mcode_mutex_unlock(&run->mu);
        if (matched_steer) {
            if (err_v) {
                const char *emsg = jstr(err_v, "message");
                app_log_warn("Codex turn/steer rejected (%s); falling back to next turn",
                             emsg ? emsg : "unknown error");
                const char *fb = steer_payload_fallback_text(&steer_pay);
                if (fb[0] || steer_pay.images.count > 0) {
                    emit_steer_rejected(run, fb, &steer_pay.images);
                }
            } else {
                emit_simple(run, EV_STATUS, "Steered — continuing...");
            }
            steer_payload_free(&steer_pay);
        }
        return;
    }

    if (!method) return;
    yyjson_val *params = yyjson_obj_get(root, "params");

    /* Server-initiated approval requests (have both id and method) */
    if (id_val && !yyjson_is_null(id_val)) {
        if (strcmp(method, "item/commandExecution/requestApproval") == 0) {
            const char *cmd = jstr(params, "command");
            const char *reason = jstr(params, "reason");
            const char *cwd = jstr(params, "cwd");
            char short_cmd[512] = "";
            summarize_command_detail(cmd, short_cmd, sizeof short_cmd);

            bool has_session = false;
            bool use_amend = false;
            char *amend_json = NULL;
            yyjson_val *avail = yyjson_is_obj(params) ? yyjson_obj_get(params, "availableDecisions") : NULL;
            if (yyjson_is_arr(avail)) {
                size_t idx, max;
                yyjson_val *dv;
                yyjson_arr_foreach(avail, idx, max, dv) {
                    if (yyjson_is_str(dv) && strcmp(yyjson_get_str(dv), "acceptForSession") == 0) {
                        has_session = true;
                        use_amend = false;
                        break;
                    } else if (yyjson_is_obj(dv) && yyjson_obj_get(dv, "acceptWithExecpolicyAmendment") && !amend_json) {
                        amend_json = yyjson_val_write(dv, 0, NULL);
                        if (amend_json) {
                            has_session = true;
                            use_amend = true;
                        }
                    }
                }
            } else {
                has_session = true;
            }

            char details[1024] = "";
            if (cmd && cmd[0] && cwd && cwd[0]) {
                snprintf(details, sizeof details, "%s\n(cwd: %s)", cmd, cwd);
            } else if (cmd && cmd[0]) {
                snprintf(details, sizeof details, "%s", cmd);
            }

            pending_approval_item *ait = calloc(1, sizeof *ait);
            if (ait) {
                ait->kind = APPROVAL_KIND_CODEX_CMD;
                approval_item_set_rpc_id(ait, id_val);
                ait->codex_use_amendment = use_amend;
                ait->payload_json = use_amend ? amend_json : NULL;
                if (!use_amend) free(amend_json);
                ait->title = dup_or_null("Approve command?");
                ait->tool_name = dup_or_null("command");
                ait->command = dup_or_null(short_cmd[0] ? short_cmd : (cmd ? cmd : ""));
                ait->reason = dup_or_null(reason ? reason : "");
                ait->details = dup_or_null(details);
                ait->can_allow_session = has_session;
                approval_queue_push(run, ait);
            } else {
                free(amend_json);
            }
            return;
        }

        if (strcmp(method, "item/fileChange/requestApproval") == 0) {
            const char *reason = jstr(params, "reason");
            const char *grant_root = jstr(params, "grantRoot");

            pending_approval_item *ait = calloc(1, sizeof *ait);
            if (ait) {
                ait->kind = APPROVAL_KIND_CODEX_FILE;
                approval_item_set_rpc_id(ait, id_val);
                ait->title = dup_or_null("Approve file changes?");
                ait->tool_name = dup_or_null("file_change");
                ait->command = dup_or_null(grant_root ? grant_root : "");
                ait->reason = dup_or_null(reason ? reason : "");
                ait->details = dup_or_null("");
                ait->can_allow_session = true;
                approval_queue_push(run, ait);
            }
            return;
        }

        if (strcmp(method, "item/permissions/requestApproval") == 0) {
            const char *reason = jstr(params, "reason");
            yyjson_val *perms = yyjson_is_obj(params) ? yyjson_obj_get(params, "permissions") : NULL;
            char *compact_perms = perms ? yyjson_val_write(perms, 0, NULL) : strdup("{}");
            char *pretty_perms = stringify_json_val(perms);

            pending_approval_item *ait = calloc(1, sizeof *ait);
            if (ait) {
                ait->kind = APPROVAL_KIND_CODEX_PERMS;
                approval_item_set_rpc_id(ait, id_val);
                ait->payload_json = compact_perms ? compact_perms : strdup("{}");
                ait->title = dup_or_null("Grant extra permissions?");
                ait->tool_name = dup_or_null("permissions");
                ait->command = dup_or_null("");
                ait->reason = dup_or_null(reason ? reason : "");
                ait->details = dup_or_null(pretty_perms ? pretty_perms : "");
                ait->can_allow_session = true;
                approval_queue_push(run, ait);
            } else {
                free(compact_perms);
            }
            free(pretty_perms);
            return;
        }

        if (strcmp(method, "item/tool/requestUserInput") == 0) {
            mcode_pending_question *pq = calloc(1, sizeof *pq);
            yyjson_val *q_arr = yyjson_is_obj(params) ? yyjson_obj_get(params, "questions") : NULL;
            if (pq && parse_questions_array(q_arr, false, pq)) {
                mcode_mutex_lock(&run->mu);
                run->question_pending = true;
                run->question_kind = QUESTION_KIND_CODEX;
                if (yyjson_is_str(id_val)) {
                    run->question_rpc_id_is_str = true;
                    snprintf(run->question_rpc_id_str, sizeof run->question_rpc_id_str,
                             "%s", yyjson_get_str(id_val));
                } else {
                    run->question_rpc_id_is_str = false;
                    run->question_rpc_id_num = yyjson_get_sint(id_val);
                }
                free(run->question_payload_json);
                run->question_payload_json = NULL;
                mcode_mutex_unlock(&run->mu);
                emit_question_request_ev(run, pq);
                free(pq);
                return;
            }
            free(pq);
        }

        if (strcmp(method, "execCommandApproval") == 0 ||
            strcmp(method, "applyPatchApproval") == 0) {
            bool is_patch = (strcmp(method, "applyPatchApproval") == 0);
            const char *reason = jstr(params, "reason");
            const char *cwd = jstr(params, "cwd");
            char *details = stringify_json_val(params);

            pending_approval_item *ait = calloc(1, sizeof *ait);
            if (ait) {
                ait->kind = APPROVAL_KIND_CODEX_LEGACY;
                approval_item_set_rpc_id(ait, id_val);
                ait->title = dup_or_null(is_patch ? "Approve patch?" : "Approve command?");
                ait->tool_name = dup_or_null(is_patch ? "file_change" : "command");
                ait->command = dup_or_null(cwd ? cwd : "");
                ait->reason = dup_or_null(reason ? reason : "");
                ait->details = dup_or_null(details ? details : "");
                ait->can_allow_session = true;
                approval_queue_push(run, ait);
            }
            free(details);
            return;
        }

        if (strcmp(method, "mcpServer/elicitation/request") == 0) {
            const char *msg = jstr(params, "message");
            const char *server = jstr(params, "serverName");
            char *details = stringify_json_val(params);

            char title[160];
            snprintf(title, sizeof title, "MCP request%s%s",
                     (server && server[0]) ? " — " : "", (server && server[0]) ? server : "");
            pending_approval_item *ait = calloc(1, sizeof *ait);
            if (ait) {
                ait->kind = APPROVAL_KIND_CODEX_ELICIT;
                approval_item_set_rpc_id(ait, id_val);
                ait->title = dup_or_null(title);
                ait->tool_name = dup_or_null("mcp");
                ait->command = dup_or_null("");
                ait->reason = dup_or_null(msg ? msg : "An MCP server is requesting confirmation.");
                ait->details = dup_or_null(details ? details : "");
                ait->can_allow_session = false;
                approval_queue_push(run, ait);
            }
            free(details);
            return;
        }

        /* Unknown server request: return JSON-RPC Method not found so server never hangs */
        yyjson_mut_doc *edoc = yyjson_mut_doc_new(NULL);
        if (edoc) {
            yyjson_mut_val *eroot = yyjson_mut_obj(edoc);
            yyjson_mut_doc_set_root(edoc, eroot);
            yyjson_mut_obj_add_str(edoc, eroot, "jsonrpc", "2.0");
            if (yyjson_is_str(id_val)) yyjson_mut_obj_add_strcpy(edoc, eroot, "id", yyjson_get_str(id_val));
            else if (yyjson_is_int(id_val)) yyjson_mut_obj_add_sint(edoc, eroot, "id", yyjson_get_sint(id_val));
            yyjson_mut_val *eobj = yyjson_mut_obj(edoc);
            yyjson_mut_obj_add_int(edoc, eobj, "code", -32601);
            yyjson_mut_obj_add_str(edoc, eobj, "message", "Unsupported client request");
            yyjson_mut_obj_add_val(edoc, eroot, "error", eobj);
            send_json_doc(run->proc, edoc);
            yyjson_mut_doc_free(edoc);
        }
        return;
    }

    if (!run->rpc_prompt_sent) return;

    if (strcmp(method, "serverRequest/resolved") == 0) {
        yyjson_val *req_id = yyjson_is_obj(params) ? yyjson_obj_get(params, "requestId") : NULL;
        approval_queue_cancel(run, req_id, NULL);
        bool clear_q = false;
        mcode_mutex_lock(&run->mu);
        if (run->question_pending) {
            if (!req_id || yyjson_is_null(req_id)) {
                clear_q = true;
            } else if (yyjson_is_str(req_id)) {
                clear_q = run->question_rpc_id_is_str &&
                          strcmp(run->question_rpc_id_str, yyjson_get_str(req_id)) == 0;
            } else if (yyjson_is_int(req_id)) {
                clear_q = !run->question_rpc_id_is_str &&
                          run->question_rpc_id_num == yyjson_get_sint(req_id);
            }
            if (clear_q) run->question_pending = false;
        }
        mcode_mutex_unlock(&run->mu);
        if (clear_q) emit_simple(run, EV_QUESTION_CLEAR, NULL);
        return;
    }

    if (strcmp(method, "item/commandExecution/outputDelta") == 0 ||
        strcmp(method, "item/fileChange/outputDelta") == 0) {
        const char *iid = jstr(params, "itemId");
        const char *delta = jstr(params, "delta");
        if (iid && iid[0] && delta && delta[0]) {
            emit_tool_output_delta(run, iid, delta);
        }
        return;
    }

    if (strcmp(method, "item/mcpToolCall/progress") == 0) {
        const char *iid = jstr(params, "itemId");
        const char *msg = jstr(params, "message");
        if (msg && msg[0]) {
            emit_simple(run, EV_STATUS, msg);
            if (iid && iid[0]) {
                char line[512];
                snprintf(line, sizeof line, "%s\n", msg);
                emit_tool_output_delta(run, iid, line);
            }
        }
        return;
    }

    if (strcmp(method, "turn/plan/updated") == 0) {
        const char *expl = jstr(params, "explanation");
        yyjson_val *plan = yyjson_is_obj(params) ? yyjson_obj_get(params, "plan") : NULL;
        if (yyjson_is_arr(plan)) {
            mcode_plan_step steps[MCODE_MAX_PLAN_STEPS];
            int sc = 0;
            size_t pi, pmax;
            yyjson_val *pv;
            yyjson_arr_foreach(plan, pi, pmax, pv) {
                if (sc >= MCODE_MAX_PLAN_STEPS || !yyjson_is_obj(pv)) continue;
                const char *stxt = jstr(pv, "step");
                const char *st = jstr(pv, "status");
                if (!stxt || !stxt[0]) continue;
                memset(&steps[sc], 0, sizeof steps[sc]);
                snprintf(steps[sc].title, sizeof steps[sc].title, "%s", stxt);
                steps[sc].status = parse_plan_step_status(st);
                ++sc;
            }
            emit_plan_update_ev(run, (expl && expl[0]) ? expl : "Plan", steps, sc);
        }
        return;
    }

    if (strcmp(method, "item/plan/delta") == 0) {
        const char *delta = jstr(params, "delta");
        if (delta && delta[0]) {
            emit_simple(run, EV_REASONING_DONE, NULL);
            emit_simple(run, EV_PLAN_DELTA, delta);
            emit_simple(run, EV_STATUS, "Drafting plan...");
        }
        return;
    }

    if (strcmp(method, "thread/compacted") == 0) {
        if (!run->codex_emitted_compacted) {
            run->codex_emitted_compacted = true;
            emit_notice_ev(run, "Context compacted", CUI_TONE_NEUTRAL);
        }
        return;
    }

    if (strcmp(method, "warning") == 0 ||
        strcmp(method, "guardianWarning") == 0 ||
        strcmp(method, "configWarning") == 0 ||
        strcmp(method, "deprecationNotice") == 0) {
        const char *msg = jstr(params, "message");
        if (!msg) msg = jstr(params, "summary");
        if (!msg) msg = jstr(params, "details");
        if (msg && msg[0]) {
            emit_notice_ev(run, msg, CUI_TONE_WARNING);
        }
        return;
    }

    if (strcmp(method, "model/rerouted") == 0) {
        const char *from_m = jstr(params, "fromModel");
        const char *to_m = jstr(params, "toModel");
        if (from_m && from_m[0] && to_m && to_m[0]) {
            char msg[256];
            snprintf(msg, sizeof msg, "Model rerouted: %s → %s", from_m, to_m);
            emit_notice_ev(run, msg, CUI_TONE_INFO);
        }
        return;
    }

    if (strcmp(method, "error") == 0) {
        yyjson_val *err_v = yyjson_is_obj(params) ? yyjson_obj_get(params, "error") : NULL;
        yyjson_val *wr_v = yyjson_is_obj(params) ? yyjson_obj_get(params, "willRetry") : NULL;
        bool will_retry = yyjson_is_bool(wr_v) && yyjson_get_bool(wr_v);
        const char *emsg = yyjson_is_obj(err_v) ? jstr(err_v, "message") : jstr(params, "message");
        if (emsg && emsg[0]) {
            if (will_retry) {
                char st[160];
                snprintf(st, sizeof st, "Retrying: %.120s", emsg);
                emit_simple(run, EV_STATUS, st);
            } else {
                emit_simple(run, EV_ERROR, emsg);
            }
        }
        return;
    }

    if (strcmp(method, "item/agentMessage/delta") == 0) {
        const char *delta = jstr(params, "delta");
        if (delta && delta[0]) {
            if (run->need_text_sep) {
                emit_simple(run, EV_TEXT_DELTA, "\n\n");
                run->need_text_sep = false;
            }
            run->streamed_text_deltas = true;
            run->has_emitted_text = true;
            emit_simple(run, EV_REASONING_DONE, NULL);
            emit_simple(run, EV_TEXT_DELTA, delta);
            emit_simple(run, EV_STATUS, "Responding...");
        }
        return;
    }

    if (strcmp(method, "item/reasoning/textDelta") == 0 ||
        strcmp(method, "item/reasoning/summaryTextDelta") == 0) {
        const char *delta = jstr(params, "delta");
        if (delta && delta[0]) {
            run->streamed_thinking_deltas = true;
            emit_simple(run, EV_REASONING_DELTA, delta);
            emit_simple(run, EV_STATUS, "Reasoning...");
        }
        return;
    }

    if (strcmp(method, "item/started") == 0 || strcmp(method, "item/completed") == 0) {
        bool is_done = (strcmp(method, "item/completed") == 0);
        yyjson_val *item = yyjson_is_obj(params) ? yyjson_obj_get(params, "item") : NULL;
        if (!yyjson_is_obj(item)) return;
        const char *itype = jstr(item, "type");
        const char *iid = jstr(item, "id");
        if (!itype) return;

        if (strcmp(itype, "agentMessage") == 0) {
            if (!is_done) {
                run->streamed_text_deltas = false;
                run->need_text_sep = run->has_emitted_text;
            } else {
                yyjson_val *q_arr = yyjson_obj_get(item, "questions");
                if (yyjson_is_arr(q_arr) && yyjson_arr_size(q_arr) > 0) {
                    mcode_pending_question *pq = calloc(1, sizeof *pq);
                    if (pq && parse_async_questions_array(q_arr, pq)) {
                        emit_simple(run, EV_REASONING_DONE, NULL);
                        emit_question_request_ev(run, pq);
                        free(pq);
                        run->streamed_text_deltas = false;
                        return;
                    }
                    free(pq);
                }
                const char *txt = jstr(item, "text");
                if (txt && txt[0] && !run->streamed_text_deltas) {
                    if (run->need_text_sep) {
                        emit_simple(run, EV_TEXT_DELTA, "\n\n");
                        run->need_text_sep = false;
                    }
                    run->has_emitted_text = true;
                    emit_simple(run, EV_REASONING_DONE, NULL);
                    emit_simple(run, EV_TEXT_DELTA, txt);
                }
                run->streamed_text_deltas = false;
            }
        } else if (strcmp(itype, "reasoning") == 0) {
            if (!is_done) {
                emit_simple(run, EV_STATUS, "Reasoning...");
            } else {
                emit_simple(run, EV_REASONING_DONE, NULL);
            }
        } else if (strcmp(itype, "commandExecution") == 0) {
            run->has_emitted_text = false;
            const char *cmd = jstr(item, "command");
            const char *out = jstr(item, "aggregatedOutput");
            yyjson_val *ec = yyjson_obj_get(item, "exitCode");
            bool has_ec = yyjson_is_num(ec);
            int exit_code = has_ec ? (int)yyjson_get_num(ec) : -1;
            const char *status = jstr(item, "status");
            bool failed = (has_ec && exit_code != 0) ||
                          (status && (strcmp(status, "failed") == 0 || strcmp(status, "declined") == 0));
            if (failed && !(status && strcmp(status, "declined") == 0) &&
                mcode_command_is_benign_probe_exit(cmd, out, exit_code)) {
                failed = false;
            }
            char short_cmd[128] = "";
            summarize_command_detail(cmd, short_cmd, sizeof short_cmd);
            if (!is_done) {
                emit_tool_start(run, iid ? iid : "cmd", "bash", short_cmd, cmd ? cmd : "");
                char st[160];
                snprintf(st, sizeof st, "Running: %s", short_cmd[0] ? short_cmd : "command");
                emit_simple(run, EV_STATUS, st);
            } else {
                emit_tool_start(run, iid ? iid : "cmd", "bash", short_cmd, cmd ? cmd : "");
                const char *res_out = out;
                if ((!res_out || !res_out[0]) && status && strcmp(status, "declined") == 0) {
                    res_out = "Permission denied by user.";
                }
                emit_tool_result_code(run, iid ? iid : "cmd", res_out ? res_out : "", failed, exit_code);
            }
        } else if (strcmp(itype, "fileChange") == 0) {
            run->has_emitted_text = false;
            yyjson_val *changes = yyjson_obj_get(item, "changes");
            mcode_str summary;
            mcode_str_init(&summary);
            char first_path[256] = "";
            if (yyjson_is_arr(changes)) {
                size_t idx, max;
                yyjson_val *c;
                yyjson_arr_foreach(changes, idx, max, c) {
                    const char *p = jstr(c, "path");
                    const char *k = jstr(c, "kind");
                    if (p) {
                        if (!first_path[0]) snprintf(first_path, sizeof first_path, "%s", p);
                        if (summary.len > 0) mcode_str_append_cstr(&summary, "\n");
                        mcode_str_append_cstr(&summary, k ? k : "edit");
                        mcode_str_append_cstr(&summary, " ");
                        mcode_str_append_cstr(&summary, p);
                    }
                }
            }
            const char *status = jstr(item, "status");
            bool failed = status && (strcmp(status, "failed") == 0 || strcmp(status, "declined") == 0);
            emit_tool_start(run, iid ? iid : "file", "file_change", first_path, mcode_str_cstr(&summary));
            if (is_done) {
                emit_tool_result(run, iid ? iid : "file",
                                 (failed && summary.len == 0) ? "File change declined or failed."
                                                              : mcode_str_cstr(&summary),
                                 failed);
            }
            mcode_str_free(&summary);
        } else if (strcmp(itype, "mcpToolCall") == 0 || strcmp(itype, "webSearch") == 0) {
            run->has_emitted_text = false;
            const char *tool = jstr(item, "tool");
            const char *query = jstr(item, "query");
            char *args_json = stringify_json_val(yyjson_obj_get(item, "arguments"));
            emit_tool_start(run, iid ? iid : itype, tool ? tool : itype,
                            query ? query : "", args_json ? args_json : "");
            free(args_json);
            if (is_done) {
                char *res_json = stringify_json_val(yyjson_obj_get(item, "result"));
                yyjson_val *err_v = yyjson_obj_get(item, "error");
                const char *status = jstr(item, "status");
                const char *err_s = NULL;
                char *err_json = NULL;
                if (err_v && !yyjson_is_null(err_v)) {
                    if (yyjson_is_str(err_v)) err_s = yyjson_get_str(err_v);
                    else if (yyjson_is_obj(err_v)) {
                        err_s = jstr(err_v, "message");
                        if (!err_s || !err_s[0]) err_json = stringify_json_val(err_v);
                    } else {
                        err_json = stringify_json_val(err_v);
                    }
                }
                bool failed = (err_v && !yyjson_is_null(err_v)) ||
                              (status && strcmp(status, "failed") == 0);
                const char *body = (err_s && err_s[0]) ? err_s
                                 : (err_json && err_json[0]) ? err_json
                                 : (res_json ? res_json : "");
                emit_tool_result(run, iid ? iid : itype, body, failed);
                free(err_json);
                free(res_json);
            }
        } else if (strcmp(itype, "imageGeneration") == 0 || strcmp(itype, "image_generation") == 0 ||
                   (strcmp(itype, "Extension") == 0 &&
                    jstr(item, "kind") && strcmp(jstr(item, "kind"), "image_gen.generation") == 0)) {
            handle_codex_image_gen_item(run, item, iid, is_done);
        } else if (strcmp(itype, "imageView") == 0 || strcmp(itype, "image_view") == 0) {
            handle_codex_image_view_item(run, item, iid, is_done);
        } else if (strcmp(itype, "plan") == 0) {
            run->has_emitted_text = false;
            if (!is_done) {
                emit_simple(run, EV_STATUS, "Drafting plan...");
            } else {
                const char *ptxt = jstr(item, "text");
                if (ptxt && ptxt[0]) {
                    emit_simple(run, EV_REASONING_DONE, NULL);
                    emit_simple(run, EV_PLAN_SET, ptxt);
                }
            }
        } else if (strcmp(itype, "dynamicToolCall") == 0) {
            run->has_emitted_text = false;
            const char *ns = jstr(item, "namespace");
            const char *tool = jstr(item, "tool");
            char tname[96];
            if (ns && ns[0] && tool && tool[0]) snprintf(tname, sizeof tname, "%s.%s", ns, tool);
            else snprintf(tname, sizeof tname, "%s", (tool && tool[0]) ? tool : "tool");
            const char *tid = (iid && iid[0]) ? iid : tname;
            char *args_json = stringify_json_val(yyjson_obj_get(item, "arguments"));
            char detail[256] = "";
            summarize_tool_input(yyjson_obj_get(item, "arguments"), detail, sizeof detail);
            emit_tool_start(run, tid, tname, detail, args_json ? args_json : "");
            free(args_json);
            if (!is_done) {
                char st[160];
                snprintf(st, sizeof st, "Running %s...", tname);
                emit_simple(run, EV_STATUS, st);
            } else {
                const char *status = jstr(item, "status");
                yyjson_val *succ_v = yyjson_obj_get(item, "success");
                bool failed = (yyjson_is_bool(succ_v) && !yyjson_get_bool(succ_v)) ||
                              (status && strcmp(status, "failed") == 0);
                yyjson_val *citems = yyjson_obj_get(item, "contentItems");
                mcode_str joined;
                mcode_str_init(&joined);
                if (yyjson_is_arr(citems)) {
                    size_t ci, cmax;
                    yyjson_val *cv;
                    yyjson_arr_foreach(citems, ci, cmax, cv) {
                        const char *ct = jstr(cv, "text");
                        if (ct && ct[0]) {
                            if (joined.len > 0) mcode_str_append_cstr(&joined, "\n");
                            mcode_str_append_cstr(&joined, ct);
                        } else if (!failed) {
                            emit_json_image_content(run, cv, tid);
                        }
                    }
                }
                emit_tool_result(run, tid, mcode_str_cstr(&joined), failed);
                mcode_str_free(&joined);
            }
        } else if (strcmp(itype, "collabAgentToolCall") == 0) {
            run->has_emitted_text = false;
            const char *tool = jstr(item, "tool");
            const char *prompt = jstr(item, "prompt");
            const char *model = jstr(item, "model");
            const char *status = jstr(item, "status");
            const char *tid = (iid && iid[0]) ? iid : "collab";
            char tname[96];
            snprintf(tname, sizeof tname, "subagent_%s", (tool && tool[0]) ? tool : "call");
            char detail[256] = "";
            if (prompt && prompt[0]) mcode_utf8_copy(detail, 121, prompt);
            else if (model && model[0]) mcode_utf8_copy(detail, sizeof detail, model);
            emit_tool_start(run, tid, tname, detail, prompt ? prompt : "");
            if (!is_done) {
                char st[160];
                snprintf(st, sizeof st, "Sub-agent: %s...", (tool && tool[0]) ? tool : "working");
                emit_simple(run, EV_STATUS, st);
            } else {
                bool failed = status && strcmp(status, "failed") == 0;
                char *states = stringify_json_val(yyjson_obj_get(item, "agentsStates"));
                emit_tool_result(run, tid, states ? states : (status ? status : "completed"), failed);
                free(states);
            }
        } else if (strcmp(itype, "subAgentActivity") == 0) {
            run->has_emitted_text = false;
            const char *apath = jstr(item, "agentPath");
            const char *model = jstr(item, "model");
            yyjson_val *kind_v = yyjson_obj_get(item, "kind");
            const char *kind_s = yyjson_is_str(kind_v) ? yyjson_get_str(kind_v)
                               : (yyjson_is_obj(kind_v) ? jstr(kind_v, "type") : NULL);
            const char *tid = (iid && iid[0]) ? iid : "subagent";
            char detail[256] = "";
            snprintf(detail, sizeof detail, "%s%s%s%s%s",
                     (apath && apath[0]) ? apath : "subagent",
                     (kind_s && kind_s[0]) ? " · " : "",
                     (kind_s && kind_s[0]) ? kind_s : "",
                     (model && model[0]) ? " (" : "",
                     (model && model[0]) ? model : "");
            if (model && model[0]) {
                size_t dl = strlen(detail);
                if (dl + 1 < sizeof detail) { detail[dl] = ')'; detail[dl + 1] = '\0'; }
            }
            emit_tool_start(run, tid, "subagent", detail, "");
            if (is_done) {
                emit_tool_result(run, tid, "", false);
            }
        } else if (strcmp(itype, "functionCallOutput") == 0) {
            if (is_done) {
                yyjson_val *out_v = yyjson_obj_get(item, "output");
                if (yyjson_is_arr(out_v)) {
                    size_t oi, omax;
                    yyjson_val *ov;
                    yyjson_arr_foreach(out_v, oi, omax, ov) {
                        emit_json_image_content(run, ov, iid ? iid : "fn");
                    }
                }
            }
        } else if (strcmp(itype, "sleep") == 0) {
            run->has_emitted_text = false;
            int64_t ms = ji64(item, "durationMs");
            char dur[48];
            if (ms >= 1000) snprintf(dur, sizeof dur, "%llds", (long long)(ms / 1000));
            else snprintf(dur, sizeof dur, "%lldms", (long long)ms);
            const char *tid = (iid && iid[0]) ? iid : "sleep";
            emit_tool_start(run, tid, "sleep", dur, "");
            if (!is_done) {
                char st[96];
                snprintf(st, sizeof st, "Waiting %s...", dur);
                emit_simple(run, EV_STATUS, st);
            } else {
                emit_tool_result(run, tid, "", false);
            }
        } else if (strcmp(itype, "enteredReviewMode") == 0) {
            if (is_done) {
                const char *rev = jstr(item, "review");
                char msg[256];
                if (rev && rev[0]) snprintf(msg, sizeof msg, "Entered review mode: %s", rev);
                else snprintf(msg, sizeof msg, "Entered review mode");
                emit_notice_ev(run, msg, CUI_TONE_INFO);
            }
        } else if (strcmp(itype, "exitedReviewMode") == 0) {
            if (is_done) {
                emit_notice_ev(run, "Exited review mode", CUI_TONE_NEUTRAL);
            }
        } else if (strcmp(itype, "contextCompaction") == 0) {
            if (!is_done) {
                emit_simple(run, EV_STATUS, "Compacting context...");
            } else if (!run->codex_emitted_compacted) {
                run->codex_emitted_compacted = true;
                emit_notice_ev(run, "Context compacted", CUI_TONE_NEUTRAL);
            }
        }
        return;
    }

    if (strcmp(method, "account/rateLimits/updated") == 0) {
        yyjson_val *rl = yyjson_is_obj(params) ? yyjson_obj_get(params, "rateLimits") : NULL;
        mcode_provider_quota q;
        memset(&q, 0, sizeof q);
        if (parse_codex_rate_snapshot(rl, &q)) {
            emit_rate_limit_ev(run, &q);
        }
        return;
    }

    if (strcmp(method, "thread/tokenUsage/updated") == 0) {
        yyjson_val *tu = yyjson_is_obj(params) ? yyjson_obj_get(params, "tokenUsage") : NULL;
        yyjson_val *tot = yyjson_is_obj(tu) ? yyjson_obj_get(tu, "total") : NULL;
        yyjson_val *last = yyjson_is_obj(tu) ? yyjson_obj_get(tu, "last") : NULL;
        if (yyjson_is_obj(tot)) {
            run->codex_turn_in_tokens = ji64(tot, "inputTokens");
            run->codex_turn_out_tokens = ji64(tot, "outputTokens");
            run->codex_turn_cached_tokens = ji64(tot, "cachedInputTokens");
        }
        if (yyjson_is_obj(last)) {
            int64_t lt = ji64(last, "totalTokens");
            if (lt <= 0) lt = ji64(last, "inputTokens") + ji64(last, "outputTokens");
            if (lt > 0) run->codex_last_ctx_tokens = lt;
        }
        int64_t cw = ji64(tu, "modelContextWindow");
        if (cw > 0) run->codex_ctx_window = cw;
        if (run->codex_turn_in_tokens > 0 || run->codex_turn_out_tokens > 0 ||
            run->codex_last_ctx_tokens > 0) {
            run->codex_emitted_live_usage = true;
            emit_usage_ev(run, run->codex_turn_in_tokens, run->codex_turn_out_tokens,
                          run->codex_turn_cached_tokens, run->codex_last_ctx_tokens,
                          run->codex_ctx_window, 0.0, true);
        }
        return;
    }

    if (strcmp(method, "turn/started") == 0) {
        yyjson_val *turn = yyjson_is_obj(params) ? yyjson_obj_get(params, "turn") : NULL;
        const char *turn_id = jstr(turn, "id");
        if (turn_id && turn_id[0]) {
            codex_rpc_set_active_turn(run, turn_id);
        }
        return;
    }

    if (strcmp(method, "turn/completed") == 0) {
        mcode_mutex_lock(&run->mu);
        bool steer_int = run->steer_interrupting;
        mcode_mutex_unlock(&run->mu);
        yyjson_val *turn = yyjson_is_obj(params) ? yyjson_obj_get(params, "turn") : NULL;
        yyjson_val *err_v = yyjson_is_obj(turn) ? yyjson_obj_get(turn, "error") : NULL;
        if (err_v && !yyjson_is_null(err_v) && !steer_int) {
            const char *emsg = yyjson_is_obj(err_v) ? jstr(err_v, "message") : NULL;
            char *s = emsg ? strdup(emsg) : stringify_json_val(err_v);
            if (s && s[0]) emit_simple(run, EV_ERROR, s);
            free(s);
        }
        codex_rpc_finish_turn(run);
    }
}

/* ---- Antigravity `agy acp` JSON-RPC parser & handshake ---- */
static void agy_acp_send_initialize(mcode_agent_run *run) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", 1);
    yyjson_mut_obj_add_str(doc, root, "method", "initialize");
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_int(doc, params, "protocolVersion", 1);
    yyjson_mut_val *caps = yyjson_mut_obj(doc);
    yyjson_mut_val *elicit = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_val(doc, elicit, "form", yyjson_mut_obj(doc));
    yyjson_mut_obj_add_val(doc, caps, "elicitation", elicit);
    yyjson_mut_obj_add_val(doc, params, "clientCapabilities", caps);
    yyjson_mut_obj_add_val(doc, root, "params", params);
    send_json_doc(run->proc, doc);
    yyjson_mut_doc_free(doc);
}

/* ---- Shared MCP config (mcp.json) translation for Codex (-c) and Antigravity ACP ---- */

static void expand_leading_tilde(const char *src, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!src || !src[0]) return;
    if (src[0] == '~' && (src[1] == '/' || src[1] == '\\' || src[1] == '\0')) {
        const char *home = mcode_home_dir();
        if (home && home[0]) {
            snprintf(out, cap, "%s%s", home, src + 1);
            return;
        }
    }
    snprintf(out, cap, "%s", src);
}

static char *read_text_file_bounded(const char *path, size_t max_bytes, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!path || !path[0]) return NULL;
    char resolved[MCODE_PATH_MAX];
    expand_leading_tilde(path, resolved, sizeof resolved);
    FILE *f = fopen(resolved, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0 || (size_t)sz > max_bytes) { fclose(f); return NULL; }
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';
    if (out_len) *out_len = got;
    return buf;
}

static yyjson_val *mcp_servers_root_obj(yyjson_val *root) {
    if (!yyjson_is_obj(root)) return NULL;
    yyjson_val *s = yyjson_obj_get(root, "mcpServers");
    if (yyjson_is_obj(s)) return s;
    s = yyjson_obj_get(root, "servers");
    if (yyjson_is_obj(s)) return s;
    return NULL;
}

static bool mcp_server_is_disabled(yyjson_val *cfg) {
    if (!yyjson_is_obj(cfg)) return true;
    yyjson_val *dis = yyjson_obj_get(cfg, "disabled");
    if (yyjson_is_bool(dis) && yyjson_get_bool(dis)) return true;
    yyjson_val *en = yyjson_obj_get(cfg, "enabled");
    if (yyjson_is_bool(en) && !yyjson_get_bool(en)) return true;
    return false;
}

static void append_toml_quoted(mcode_str *out, const char *s) {
    mcode_str_append_cstr(out, "\"");
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; ++p) {
        switch (*p) {
        case '\\': mcode_str_append_cstr(out, "\\\\"); break;
        case '"':  mcode_str_append_cstr(out, "\\\""); break;
        case '\n': mcode_str_append_cstr(out, "\\n"); break;
        case '\r': mcode_str_append_cstr(out, "\\r"); break;
        case '\t': mcode_str_append_cstr(out, "\\t"); break;
        default:
            if (*p < 0x20) {
                char esc[8];
                snprintf(esc, sizeof esc, "\\u%04x", (unsigned)*p);
                mcode_str_append_cstr(out, esc);
            } else {
                char ch = (char)*p;
                mcode_str_append(out, &ch, 1);
            }
            break;
        }
    }
    mcode_str_append_cstr(out, "\"");
}

static void append_toml_str_map(mcode_str *out, yyjson_val *obj) {
    mcode_str_append_cstr(out, "{");
    size_t idx, max;
    yyjson_val *k, *v;
    bool first = true;
    yyjson_obj_foreach(obj, idx, max, k, v) {
        const char *ks = yyjson_get_str(k);
        const char *vs = yyjson_get_str(v);
        if (!ks || !ks[0] || !vs) continue;
        if (!first) mcode_str_append_cstr(out, ",");
        append_toml_quoted(out, ks);
        mcode_str_append_cstr(out, "=");
        append_toml_quoted(out, vs);
        first = false;
    }
    mcode_str_append_cstr(out, "}");
}

static bool sanitize_codex_mcp_name(const char *raw, char *out, size_t cap) {
    if (!raw || !out || cap < 2) return false;
    size_t w = 0;
    for (const unsigned char *p = (const unsigned char *)raw; *p && w + 1 < cap; ++p) {
        if (isalnum(*p) || *p == '_' || *p == '-') out[w++] = (char)*p;
        else out[w++] = '_';
    }
    out[w] = '\0';
    return w > 0;
}

int mcode_agent_format_codex_mcp_overrides(const char *json, size_t len,
                                           char **out_overrides, int max_out) {
    if (!json || len == 0 || !out_overrides || max_out <= 0) return 0;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return 0;
    yyjson_val *servers = mcp_servers_root_obj(yyjson_doc_get_root(doc));
    if (!servers) {
        yyjson_doc_free(doc);
        return 0;
    }

    int count = 0;
    size_t idx, max;
    yyjson_val *k, *cfg;
    yyjson_obj_foreach(servers, idx, max, k, cfg) {
        if (count >= max_out) break;
        const char *raw_name = yyjson_get_str(k);
        if (!raw_name || !raw_name[0] || mcp_server_is_disabled(cfg)) continue;
        char safe_name[128];
        if (!sanitize_codex_mcp_name(raw_name, safe_name, sizeof safe_name)) continue;

        const char *url = jstr(cfg, "url");
        const char *cmd = jstr(cfg, "command");
        if ((!url || !url[0]) && (!cmd || !cmd[0])) continue;

        mcode_str ov;
        mcode_str_init(&ov);
        mcode_str_append_cstr(&ov, "mcp_servers.");
        mcode_str_append_cstr(&ov, safe_name);
        mcode_str_append_cstr(&ov, "={");
        if (url && url[0]) {
            mcode_str_append_cstr(&ov, "url=");
            append_toml_quoted(&ov, url);
            yyjson_val *hdrs = yyjson_obj_get(cfg, "headers");
            if (!yyjson_is_obj(hdrs)) hdrs = yyjson_obj_get(cfg, "http_headers");
            if (yyjson_is_obj(hdrs) && yyjson_obj_size(hdrs) > 0) {
                mcode_str_append_cstr(&ov, ",http_headers=");
                append_toml_str_map(&ov, hdrs);
            }
        } else {
            mcode_str_append_cstr(&ov, "command=");
            append_toml_quoted(&ov, cmd);
            yyjson_val *args = yyjson_obj_get(cfg, "args");
            if (yyjson_is_arr(args) && yyjson_arr_size(args) > 0) {
                mcode_str_append_cstr(&ov, ",args=[");
                size_t ai, amax;
                yyjson_val *av;
                bool first = true;
                yyjson_arr_foreach(args, ai, amax, av) {
                    const char *as = yyjson_get_str(av);
                    if (!as) continue;
                    if (!first) mcode_str_append_cstr(&ov, ",");
                    append_toml_quoted(&ov, as);
                    first = false;
                }
                mcode_str_append_cstr(&ov, "]");
            }
            yyjson_val *env = yyjson_obj_get(cfg, "env");
            if (yyjson_is_obj(env) && yyjson_obj_size(env) > 0) {
                mcode_str_append_cstr(&ov, ",env=");
                append_toml_str_map(&ov, env);
            }
            const char *cwd = jstr(cfg, "cwd");
            if (cwd && cwd[0]) {
                mcode_str_append_cstr(&ov, ",cwd=");
                append_toml_quoted(&ov, cwd);
            }
        }
        mcode_str_append_cstr(&ov, "}");
        if (ov.data && ov.len > 0) {
            out_overrides[count++] = ov.data;
        } else {
            mcode_str_free(&ov);
        }
    }

    yyjson_doc_free(doc);
    return count;
}

static void append_acp_kv_array(yyjson_mut_doc *doc, yyjson_mut_val *parent,
                                const char *field_name, yyjson_val *obj) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    if (yyjson_is_obj(obj)) {
        size_t idx, max;
        yyjson_val *k, *v;
        yyjson_obj_foreach(obj, idx, max, k, v) {
            const char *ks = yyjson_get_str(k);
            const char *vs = yyjson_get_str(v);
            if (!ks || !ks[0] || !vs) continue;
            yyjson_mut_val *pair = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, pair, "name", ks);
            yyjson_mut_obj_add_strcpy(doc, pair, "value", vs);
            yyjson_mut_arr_append(arr, pair);
        }
    }
    yyjson_mut_obj_add_val(doc, parent, field_name, arr);
}

static void append_acp_mcp_servers_from_json(yyjson_mut_doc *doc, yyjson_mut_val *arr,
                                             const char *json, size_t len) {
    if (!doc || !arr || !json || len == 0) return;
    yyjson_doc *src = yyjson_read(json, len, 0);
    if (!src) return;
    yyjson_val *servers = mcp_servers_root_obj(yyjson_doc_get_root(src));
    if (!servers) {
        yyjson_doc_free(src);
        return;
    }

    size_t idx, max;
    yyjson_val *k, *cfg;
    yyjson_obj_foreach(servers, idx, max, k, cfg) {
        const char *name = yyjson_get_str(k);
        if (!name || !name[0] || mcp_server_is_disabled(cfg)) continue;
        const char *url = jstr(cfg, "url");
        const char *cmd = jstr(cfg, "command");
        if (url && url[0]) {
            const char *raw_type = jstr(cfg, "type");
            const char *acp_type = (raw_type && str_eq_ci_local(raw_type, "sse")) ? "sse" : "http";
            yyjson_mut_val *srv = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, srv, "type", acp_type);
            yyjson_mut_obj_add_strcpy(doc, srv, "name", name);
            yyjson_mut_obj_add_strcpy(doc, srv, "url", url);
            yyjson_val *hdrs = yyjson_obj_get(cfg, "headers");
            if (!yyjson_is_obj(hdrs)) hdrs = yyjson_obj_get(cfg, "http_headers");
            append_acp_kv_array(doc, srv, "headers", hdrs);
            yyjson_mut_arr_append(arr, srv);
        } else if (cmd && cmd[0]) {
            yyjson_mut_val *srv = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, srv, "name", name);
            yyjson_mut_obj_add_strcpy(doc, srv, "command", cmd);
            yyjson_mut_val *args_arr = yyjson_mut_arr(doc);
            yyjson_val *args = yyjson_obj_get(cfg, "args");
            if (yyjson_is_arr(args)) {
                size_t ai, amax;
                yyjson_val *av;
                yyjson_arr_foreach(args, ai, amax, av) {
                    const char *as = yyjson_get_str(av);
                    if (as) yyjson_mut_arr_add_strcpy(doc, args_arr, as);
                }
            }
            yyjson_mut_obj_add_val(doc, srv, "args", args_arr);
            append_acp_kv_array(doc, srv, "env", yyjson_obj_get(cfg, "env"));
            yyjson_mut_arr_append(arr, srv);
        }
    }
    yyjson_doc_free(src);
}

char *mcode_agent_build_acp_mcp_servers_json(const char *json, size_t len) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return NULL;
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    yyjson_mut_doc_set_root(doc, arr);
    append_acp_mcp_servers_from_json(doc, arr, json, len);
    char *out = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    return out;
}

static void agy_acp_send_session_open(mcode_agent_run *run, bool load, int rpc_id) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", rpc_id);
    yyjson_mut_obj_add_str(doc, root, "method", load ? "session/load" : "session/new");
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    if (load) {
        yyjson_mut_obj_add_strcpy(doc, params, "sessionId", run->init_session_id);
    }
    yyjson_mut_obj_add_strcpy(doc, params, "cwd", run->init_cwd[0] ? run->init_cwd : ".");
    yyjson_mut_val *mcp_arr = yyjson_mut_arr(doc);
    if (run->init_mcp_path[0]) {
        size_t mlen = 0;
        char *mjson = read_text_file_bounded(run->init_mcp_path, 2 * 1024 * 1024, &mlen);
        if (mjson) {
            append_acp_mcp_servers_from_json(doc, mcp_arr, mjson, mlen);
            free(mjson);
        }
    }
    yyjson_mut_obj_add_val(doc, params, "mcpServers", mcp_arr);
    yyjson_mut_obj_add_val(doc, root, "params", params);
    send_json_doc_run(run, doc);
    yyjson_mut_doc_free(doc);
}

static bool agy_acp_send_cancel(mcode_agent_run *run) {
    if (!run || !run->proc) return false;
    char sid[MCODE_SESSION_MAX] = "";
    mcode_mutex_lock(&run->mu);
    snprintf(sid, sizeof sid, "%s", run->active_session_id);
    mcode_mutex_unlock(&run->mu);
    if (!sid[0]) return false;

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_str(doc, root, "method", "session/cancel");
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, params, "sessionId", sid);
    yyjson_mut_obj_add_val(doc, root, "params", params);
    bool ok = send_json_doc_run(run, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

static void agy_append_prompt_parts(yyjson_mut_doc *doc, yyjson_mut_val *prompt_arr,
                                    const char *text,
                                    const char *const *images, int image_count,
                                    const char *workdir) {
    char (*img_paths)[MCODE_PATH_MAX] = calloc((size_t)MCODE_MAX_PROMPT_IMAGES, sizeof *img_paths);
    int img_count = img_paths
        ? collect_prompt_local_images(text, images, image_count, workdir,
                                      img_paths, MCODE_MAX_PROMPT_IMAGES)
        : 0;
    mcode_str wire_text;
    mcode_str_init(&wire_text);
    if (text && text[0]) mcode_str_append_cstr(&wire_text, text);
    int added = 0;
    for (int i = 0; i < img_count; ++i) {
        const char *mime = NULL;
        char *b64 = NULL;
        if (encode_file_base64(img_paths[i], &mime, &b64)) {
            yyjson_mut_val *im = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, im, "type", "image");
            yyjson_mut_obj_add_strcpy(doc, im, "mimeType", mime);
            yyjson_mut_obj_add_strcpy(doc, im, "data", b64);
            yyjson_mut_arr_append(prompt_arr, im);
            free(b64);
            ++added;
        } else {
            if (wire_text.len > 0) mcode_str_append_cstr(&wire_text, "\n");
            mcode_str_append_cstr(&wire_text, "[Attached image file: ");
            mcode_str_append_cstr(&wire_text, img_paths[i]);
            mcode_str_append_cstr(&wire_text, "]");
        }
    }
    free(img_paths);
    if (wire_text.len > 0 || added == 0) {
        yyjson_mut_val *part = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, part, "type", "text");
        yyjson_mut_obj_add_strcpy(doc, part, "text", mcode_str_cstr(&wire_text));
        yyjson_mut_arr_append(prompt_arr, part);
    }
    mcode_str_free(&wire_text);
}

static bool agy_acp_send_steer_prompt(mcode_agent_run *run, const char *session_id,
                                      const char *message,
                                      const char *const *images, int image_count,
                                      bool *out_already_flushed) {
    if (out_already_flushed) *out_already_flushed = false;
    bool has_text = (message && message[0]);
    bool has_imgs = (images && image_count > 0);
    if (!run || !run->proc || !session_id || !session_id[0] || (!has_text && !has_imgs)) {
        return false;
    }

    int64_t rpc_id = 0;
    bool tracked_open = false;
    bool tracked_steer = false;
    mcode_mutex_lock(&run->mu);
    if (run->agy_open_prompt_count >= 16 || run->inflight_steer_count >= 16) {
        mcode_mutex_unlock(&run->mu);
        return false;
    }
    if (run->next_rpc_id < 100) run->next_rpc_id = 100;
    rpc_id = run->next_rpc_id++;
    run->agy_open_prompts[run->agy_open_prompt_count++] = rpc_id;
    tracked_open = true;
    char *copy = strdup(message ? message : "");
    if (copy) {
        int idx = run->inflight_steer_count++;
        run->inflight_steer_ids[idx] = rpc_id;
        memset(&run->inflight_steers[idx], 0, sizeof run->inflight_steers[idx]);
        run->inflight_steers[idx].text = copy;
        mcode_image_list_init(&run->inflight_steers[idx].images);
        if (has_imgs) {
            mcode_image_list_append_from(&run->inflight_steers[idx].images, images, image_count);
        }
        tracked_steer = true;
    }
    mcode_mutex_unlock(&run->mu);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        bool removed_steer = false;
        mcode_mutex_lock(&run->mu);
        if (tracked_open) {
            for (int i = 0; i < run->agy_open_prompt_count; ++i) {
                if (run->agy_open_prompts[i] == rpc_id) {
                    for (int j = i + 1; j < run->agy_open_prompt_count; ++j) {
                        run->agy_open_prompts[j - 1] = run->agy_open_prompts[j];
                    }
                    run->agy_open_prompt_count--;
                    break;
                }
            }
        }
        if (tracked_steer) {
            for (int i = 0; i < run->inflight_steer_count; ++i) {
                if (run->inflight_steer_ids[i] == rpc_id) {
                    steer_payload_free(&run->inflight_steers[i]);
                    for (int j = i + 1; j < run->inflight_steer_count; ++j) {
                        run->inflight_steer_ids[j - 1] = run->inflight_steer_ids[j];
                        run->inflight_steers[j - 1] = run->inflight_steers[j];
                    }
                    run->inflight_steer_count--;
                    removed_steer = true;
                    break;
                }
            }
        }
        mcode_mutex_unlock(&run->mu);
        if (tracked_steer && !removed_steer && out_already_flushed) *out_already_flushed = true;
        return false;
    }

    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_sint(doc, root, "id", rpc_id);
    yyjson_mut_obj_add_str(doc, root, "method", "session/prompt");
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, params, "sessionId", session_id);
    yyjson_mut_val *prompt_arr = yyjson_mut_arr(doc);
    agy_append_prompt_parts(doc, prompt_arr, message ? message : "", images, image_count, run->init_cwd);
    yyjson_mut_obj_add_val(doc, params, "prompt", prompt_arr);
    yyjson_mut_obj_add_val(doc, root, "params", params);
    bool ok = send_json_doc_run(run, doc);
    yyjson_mut_doc_free(doc);

    if (!ok) {
        bool removed_steer = false;
        mcode_mutex_lock(&run->mu);
        if (tracked_open) {
            for (int i = 0; i < run->agy_open_prompt_count; ++i) {
                if (run->agy_open_prompts[i] == rpc_id) {
                    for (int j = i + 1; j < run->agy_open_prompt_count; ++j) {
                        run->agy_open_prompts[j - 1] = run->agy_open_prompts[j];
                    }
                    run->agy_open_prompt_count--;
                    break;
                }
            }
        }
        if (tracked_steer) {
            for (int i = 0; i < run->inflight_steer_count; ++i) {
                if (run->inflight_steer_ids[i] == rpc_id) {
                    steer_payload_free(&run->inflight_steers[i]);
                    for (int j = i + 1; j < run->inflight_steer_count; ++j) {
                        run->inflight_steer_ids[j - 1] = run->inflight_steer_ids[j];
                        run->inflight_steers[j - 1] = run->inflight_steers[j];
                    }
                    run->inflight_steer_count--;
                    removed_steer = true;
                    break;
                }
            }
        }
        mcode_mutex_unlock(&run->mu);
        if (tracked_steer && !removed_steer && out_already_flushed) *out_already_flushed = true;
    }
    return ok;
}

static void agy_acp_finish_turn(mcode_agent_run *run);
static void agy_acp_send_initial_prompt(mcode_agent_run *run);

static void agy_acp_send_configure_and_prompt(mcode_agent_run *run) {
    /* 1. Configure permission mode unless running with --dangerously-skip-permissions */
    if (run->init_perm_mode != MCODE_PERM_FULL_ACCESS) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
            yyjson_mut_obj_add_int(doc, root, "id", 3);
            yyjson_mut_obj_add_str(doc, root, "method", "session/set_mode");
            yyjson_mut_val *params = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, params, "sessionId", run->active_session_id);
            const char *mode_id = (run->init_perm_mode == MCODE_PERM_PLAN) ? "plan"
                                : (run->init_perm_mode == MCODE_PERM_SUPERVISED) ? "default"
                                : "accept-edits";
            yyjson_mut_obj_add_str(doc, params, "modeId", mode_id);
            yyjson_mut_obj_add_val(doc, root, "params", params);
            send_json_doc(run->proc, doc);
            yyjson_mut_doc_free(doc);
        }
    }
    /* 2. Apply selected model if configured */
    if (run->init_model[0]) {
        bool sent = false;
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
            yyjson_mut_obj_add_int(doc, root, "id", 4);
            yyjson_mut_obj_add_str(doc, root, "method", "session/set_model");
            yyjson_mut_val *params = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, params, "sessionId", run->active_session_id);
            yyjson_mut_obj_add_strcpy(doc, params, "modelId", run->init_model);
            yyjson_mut_obj_add_val(doc, root, "params", params);
            sent = send_json_doc(run->proc, doc);
            yyjson_mut_doc_free(doc);
        }
        if (!sent) {
            emit_simple(run, EV_ERROR, "Could not select the Antigravity model.");
            agy_acp_finish_turn(run);
        }
        return;
    }
    agy_acp_send_initial_prompt(run);
}

static void agy_acp_send_initial_prompt(mcode_agent_run *run) {
    char sid[MCODE_SESSION_MAX] = "";
    agent_steer_payload *queued = NULL;
    int queued_n = 0;
    {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
            yyjson_mut_obj_add_int(doc, root, "id", 5);
            yyjson_mut_obj_add_str(doc, root, "method", "session/prompt");
            yyjson_mut_val *params = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, params, "sessionId", run->active_session_id);
            yyjson_mut_val *prompt_arr = yyjson_mut_arr(doc);
            agy_append_prompt_parts(doc, prompt_arr,
                                    run->init_prompt ? run->init_prompt : "",
                                    (const char *const *)run->init_images.items,
                                    run->init_images.count, run->init_cwd);
            yyjson_mut_obj_add_val(doc, params, "prompt", prompt_arr);
            yyjson_mut_obj_add_val(doc, root, "params", params);
            mcode_mutex_lock(&run->mu);
            if (run->stop_requested || run->rpc_prompt_sent) {
                mcode_mutex_unlock(&run->mu);
                yyjson_mut_doc_free(doc);
                return;
            }
            run->rpc_prompt_sent = true;
            run->agy_open_prompts[0] = 5;
            run->agy_open_prompt_count = 1;
            snprintf(sid, sizeof sid, "%s", run->active_session_id);
            if (run->pending_live_steer_count > 0) {
                queued = run->pending_live_steers;
                queued_n = run->pending_live_steer_count;
                run->pending_live_steers = NULL;
                run->pending_live_steer_count = 0;
                run->pending_live_steer_cap = 0;
            }
            mcode_mutex_unlock(&run->mu);
            send_json_doc_run(run, doc);
            yyjson_mut_doc_free(doc);
        }
    }
    for (int i = 0; i < queued_n; ++i) {
        if ((queued[i].text && queued[i].text[0]) || queued[i].images.count > 0) {
            bool already_flushed = false;
            if (!agy_acp_send_steer_prompt(run, sid, queued[i].text,
                                           (const char *const *)queued[i].images.items,
                                           queued[i].images.count, &already_flushed) &&
                !already_flushed) {
                emit_steer_rejected(run, steer_payload_fallback_text(&queued[i]), &queued[i].images);
            }
        }
        steer_payload_free(&queued[i]);
    }
    free(queued);
}

static void agy_acp_finish_turn(mcode_agent_run *run) {
    flush_unsent_live_steers(run);
    mcode_mutex_lock(&run->mu);
    run->rpc_turn_done = true;
    run->question_pending = false;
    approval_queue_clear_locked(run);
    mcode_mutex_unlock(&run->mu);
    emit_simple(run, EV_APPROVAL_CLEAR, NULL);
    emit_simple(run, EV_QUESTION_CLEAR, NULL);
    emit_simple(run, EV_REASONING_DONE, NULL);
    mcode_proc_stop(run->proc);
}

static char *extract_acp_tool_output(yyjson_val *upd) {
    yyjson_val *raw_out = yyjson_obj_get(upd, "rawOutput");
    if (raw_out && !yyjson_is_null(raw_out)) {
        char *s = stringify_json_val(raw_out);
        if (s && s[0]) return s;
        free(s);
    }
    yyjson_val *content = yyjson_obj_get(upd, "content");
    if (yyjson_is_arr(content)) {
        mcode_str joined;
        mcode_str_init(&joined);
        size_t i, max;
        yyjson_val *item;
        yyjson_arr_foreach(content, i, max, item) {
            const char *itype = jstr(item, "type");
            if (itype && strcmp(itype, "diff") == 0) {
                const char *dp = jstr(item, "path");
                const char *nt = jstr(item, "newText");
                if (joined.len > 0) mcode_str_append_cstr(&joined, "\n");
                if (dp && dp[0]) {
                    mcode_str_append_cstr(&joined, "diff ");
                    mcode_str_append_cstr(&joined, dp);
                    if (nt && nt[0]) mcode_str_append_cstr(&joined, "\n");
                }
                if (nt && nt[0]) mcode_str_append_cstr(&joined, nt);
                continue;
            }
            if (itype && strcmp(itype, "resource_link") == 0) {
                const char *uri = jstr(item, "uri");
                const char *name = jstr(item, "name");
                if ((uri && uri[0]) || (name && name[0])) {
                    if (joined.len > 0) mcode_str_append_cstr(&joined, "\n");
                    if (name && name[0]) {
                        mcode_str_append_cstr(&joined, name);
                        if (uri && uri[0]) mcode_str_append_cstr(&joined, " — ");
                    }
                    if (uri && uri[0]) mcode_str_append_cstr(&joined, uri);
                }
                continue;
            }
            const char *txt = jstr(item, "text");
            if (!txt) {
                yyjson_val *inner = yyjson_obj_get(item, "content");
                txt = jstr(inner, "text");
            }
            if (txt && txt[0]) {
                if (joined.len > 0) mcode_str_append_cstr(&joined, "\n");
                mcode_str_append_cstr(&joined, txt);
            }
        }
        if (joined.len > 0) return joined.data;
        mcode_str_free(&joined);
    }
    return NULL;
}

static int parse_agy_commands_val(yyjson_val *cmds_arr, mcode_provider_cmd *out, int max_out);

static void agy_acp_send_elicitation_decline(mcode_agent_run *run, yyjson_val *id_val) {
    if (!run || !run->proc || !id_val) return;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    if (yyjson_is_str(id_val)) {
        yyjson_mut_obj_add_strcpy(doc, root, "id", yyjson_get_str(id_val));
    } else {
        yyjson_mut_obj_add_sint(doc, root, "id", yyjson_get_sint(id_val));
    }
    yyjson_mut_val *res = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, res, "action", "decline");
    yyjson_mut_obj_add_val(doc, root, "result", res);
    send_json_doc(run->proc, doc);
    yyjson_mut_doc_free(doc);
}

static void parse_agy_acp_json(mcode_agent_run *run, yyjson_val *root) {
    const char *method = jstr(root, "method");
    yyjson_val *id_val = yyjson_obj_get(root, "id");

    /* Responses to our outgoing JSON-RPC requests */
    if (!method && id_val && yyjson_is_int(id_val)) {
        int64_t rid = yyjson_get_sint(id_val);
        yyjson_val *err_v = yyjson_obj_get(root, "error");
        yyjson_val *res_v = yyjson_obj_get(root, "result");

        if (rid == 1) {
            if (err_v) {
                const char *emsg = jstr(err_v, "message");
                emit_simple(run, EV_ERROR, emsg ? emsg : "Antigravity ACP initialize failed.");
                agy_acp_finish_turn(run);
                return;
            }
            agy_acp_send_session_open(run, run->init_session_id[0] != '\0', 2);
            return;
        }

        if (rid == 2 || rid == 20) {
            if (err_v) {
                if (rid == 2 && run->init_session_id[0]) {
                    /* Session could not be loaded: fall back to a fresh session */
                    run->init_session_id[0] = '\0';
                    agent_run_activate_fallback_prompt(run);
                    agy_acp_send_session_open(run, false, 20);
                    return;
                }
                const char *emsg = jstr(err_v, "message");
                emit_simple(run, EV_ERROR, emsg ? emsg : "Antigravity ACP session open failed.");
                agy_acp_finish_turn(run);
                return;
            }
            const char *sid = jstr(res_v, "sessionId");
            if (!sid || !sid[0]) sid = run->init_session_id;
            if (sid && sid[0]) {
                mcode_mutex_lock(&run->mu);
                snprintf(run->active_session_id, sizeof run->active_session_id, "%s", sid);
                mcode_mutex_unlock(&run->mu);
                emit_simple(run, EV_SESSION, sid);
                agy_acp_send_configure_and_prompt(run);
            } else {
                emit_simple(run, EV_ERROR, "Antigravity ACP did not return a session ID.");
                agy_acp_finish_turn(run);
            }
            return;
        }

        if (rid == 4) {
            if (err_v) {
                const char *message = jstr(err_v, "message");
                emit_simple(run, EV_ERROR, message ? message : "Antigravity could not select the requested model.");
                agy_acp_finish_turn(run);
            } else {
                agy_acp_send_initial_prompt(run);
            }
            return;
        }

        /* Responses to the initial `session/prompt` (id 5) or any live-steer `session/prompt` (id >= 100).
         * When a live steer joins a running turn, `agy acp` immediately resolves the earlier prompt ID
         * and transfers turn ownership to the new prompt ID — so we only finish once all open prompts close. */
        bool matched_prompt = false;
        bool all_prompts_closed = false;
        bool matched_steer = false;
        bool steer_int = false;
        agent_steer_payload steer_pay = { 0 };
        mcode_mutex_lock(&run->mu);
        steer_int = run->steer_interrupting;
        for (int i = 0; i < run->agy_open_prompt_count; ++i) {
            if (run->agy_open_prompts[i] == rid) {
                matched_prompt = true;
                for (int j = i + 1; j < run->agy_open_prompt_count; ++j) {
                    run->agy_open_prompts[j - 1] = run->agy_open_prompts[j];
                }
                run->agy_open_prompt_count--;
                break;
            }
        }
        if (!matched_prompt && rid == 5) {
            matched_prompt = true;
        }
        all_prompts_closed = (run->agy_open_prompt_count == 0);
        for (int i = 0; i < run->inflight_steer_count; ++i) {
            if (run->inflight_steer_ids[i] == rid) {
                matched_steer = true;
                steer_pay = run->inflight_steers[i];
                for (int j = i + 1; j < run->inflight_steer_count; ++j) {
                    run->inflight_steer_ids[j - 1] = run->inflight_steer_ids[j];
                    run->inflight_steers[j - 1] = run->inflight_steers[j];
                }
                run->inflight_steer_count--;
                break;
            }
        }
        mcode_mutex_unlock(&run->mu);

        if (matched_prompt) {
            if (err_v) {
                const char *emsg = jstr(err_v, "message");
                if (matched_steer && !steer_int &&
                    ((steer_pay.text && steer_pay.text[0]) || steer_pay.images.count > 0)) {
                    app_log_warn("Antigravity ACP live steer rejected (%s); falling back to next turn",
                                 emsg ? emsg : "unknown error");
                    emit_steer_rejected(run, steer_pay.text, &steer_pay.images);
                } else if (!steer_int) {
                    emit_simple(run, EV_ERROR, emsg ? emsg : "Antigravity ACP prompt failed.");
                }
            } else if (yyjson_is_obj(res_v)) {
                yyjson_val *usage = yyjson_obj_get(res_v, "usage");
                if (yyjson_is_obj(usage)) {
                    int64_t in_tok = ji64(usage, "inputTokens");
                    int64_t out_tok = ji64(usage, "outputTokens");
                    int64_t cached = ji64(usage, "cachedReadTokens");
                    int64_t ctx_win = ji64(usage, "contextWindow");
                    if (in_tok > 0 || out_tok > 0 || cached > 0) {
                        emit_usage_ev(run, in_tok, out_tok, cached, 0, ctx_win, 0.0, false);
                    }
                }
                if (!all_prompts_closed) {
                    /* Earlier prompt resolved because a live steer prompt took over the active turn */
                    emit_simple(run, EV_STATUS, "Steered — continuing...");
                }
            }
            if (all_prompts_closed) {
                agy_acp_finish_turn(run);
            }
        }
        steer_payload_free(&steer_pay);
        return;
    }

    if (!method) return;
    yyjson_val *params = yyjson_obj_get(root, "params");

    /* Interactive permission request from Antigravity ACP */
    if (strcmp(method, "session/request_permission") == 0 && id_val && !yyjson_is_null(id_val)) {
        yyjson_val *tc = yyjson_is_obj(params) ? yyjson_obj_get(params, "toolCall") : NULL;
        const char *tname = jstr(tc, "name");
        const char *tc_title = jstr(tc, "title");
        if (!tname || !tname[0]) tname = "tool";
        yyjson_val *raw_in = yyjson_is_obj(tc) ? yyjson_obj_get(tc, "rawInput") : NULL;
        if (!raw_in && yyjson_is_obj(tc)) raw_in = yyjson_obj_get(tc, "args");

        char detail[256] = "";
        summarize_tool_input(raw_in, detail, sizeof detail);
        if (!detail[0] && tc_title && tc_title[0]) {
            mcode_utf8_copy(detail, sizeof detail, tc_title);
        }
        const char *summary = jstr(raw_in, "toolSummary");
        char *pretty_in = stringify_json_val(raw_in);

        char allow_opt[64] = "";
        char allow_always_opt[64] = "";
        char deny_opt[64] = "";
        yyjson_val *opts = yyjson_is_obj(params) ? yyjson_obj_get(params, "options") : NULL;
        if (yyjson_is_arr(opts)) {
            size_t i, max;
            yyjson_val *ov;
            yyjson_arr_foreach(opts, i, max, ov) {
                const char *oid = jstr(ov, "optionId");
                const char *kind = jstr(ov, "kind");
                if (!oid || !oid[0]) continue;
                if (kind && strcmp(kind, "allow_always") == 0 && !allow_always_opt[0]) {
                    snprintf(allow_always_opt, sizeof allow_always_opt, "%s", oid);
                } else if (kind && strncmp(kind, "allow", 5) == 0 && !allow_opt[0]) {
                    snprintf(allow_opt, sizeof allow_opt, "%s", oid);
                } else if (kind && strncmp(kind, "reject", 6) == 0 && !deny_opt[0]) {
                    snprintf(deny_opt, sizeof deny_opt, "%s", oid);
                }
            }
        }
        if (!allow_opt[0]) snprintf(allow_opt, sizeof allow_opt, "allow");
        if (!deny_opt[0]) snprintf(deny_opt, sizeof deny_opt, "deny");

        char title[160];
        if (strcmp(tname, "run_command") == 0) {
            snprintf(title, sizeof title, "Approve command?");
        } else {
            snprintf(title, sizeof title, "Allow %s?", tname);
        }
        pending_approval_item *ait = calloc(1, sizeof *ait);
        if (ait) {
            ait->kind = APPROVAL_KIND_AGY_ACP;
            approval_item_set_rpc_id(ait, id_val);
            snprintf(ait->allow_opt, sizeof ait->allow_opt, "%s", allow_opt);
            snprintf(ait->allow_always_opt, sizeof ait->allow_always_opt, "%s", allow_always_opt);
            snprintf(ait->deny_opt, sizeof ait->deny_opt, "%s", deny_opt);
            ait->title = dup_or_null(title);
            ait->tool_name = dup_or_null(tname);
            ait->command = dup_or_null(detail);
            ait->reason = dup_or_null(summary ? summary : "");
            ait->details = dup_or_null(pretty_in ? pretty_in : "");
            ait->can_allow_session = (allow_always_opt[0] != '\0');
            approval_queue_push(run, ait);
        }
        free(pretty_in);
        return;
    }

    /* Interactive ACP form elicitation (e.g. Antigravity ask_question) */
    if (strcmp(method, "elicitation/create") == 0 && id_val && !yyjson_is_null(id_val)) {
        const char *mode = jstr(params, "mode");
        if (mode && mode[0] && strcmp(mode, "form") != 0) {
            agy_acp_send_elicitation_decline(run, id_val);
            return;
        }
        mcode_pending_question *pq = calloc(1, sizeof *pq);
        if (pq && parse_acp_elicitation_schema(params, pq)) {
            mcode_mutex_lock(&run->mu);
            run->question_pending = true;
            run->question_kind = QUESTION_KIND_AGY_ELICIT;
            if (yyjson_is_str(id_val)) {
                run->question_rpc_id_is_str = true;
                snprintf(run->question_rpc_id_str, sizeof run->question_rpc_id_str,
                         "%s", yyjson_get_str(id_val));
            } else {
                run->question_rpc_id_is_str = false;
                run->question_rpc_id_num = yyjson_get_sint(id_val);
            }
            free(run->question_payload_json);
            run->question_payload_json = NULL;
            mcode_mutex_unlock(&run->mu);
            emit_question_request_ev(run, pq);
            free(pq);
            return;
        }
        free(pq);
        agy_acp_send_elicitation_decline(run, id_val);
        return;
    }

    /* Interactive user question request from Antigravity ACP (legacy custom methods) */
    if ((strcmp(method, "session/ask_user") == 0 ||
         strcmp(method, "session/request_user_input") == 0 ||
         strcmp(method, "ask_user") == 0 ||
         strcmp(method, "request_user_input") == 0 ||
         strcmp(method, "user/input") == 0) &&
        id_val && !yyjson_is_null(id_val)) {
        mcode_pending_question *pq = calloc(1, sizeof *pq);
        bool parsed = false;
        if (pq) {
            yyjson_val *q_arr = yyjson_is_obj(params) ? yyjson_obj_get(params, "questions") : NULL;
            if (q_arr) {
                parsed = parse_questions_array(q_arr, true, pq);
            } else if (yyjson_is_obj(params)) {
                const char *qtxt = jstr(params, "question");
                if (!qtxt || !qtxt[0]) qtxt = jstr(params, "prompt");
                if (!qtxt || !qtxt[0]) qtxt = jstr(params, "message");
                if (qtxt && qtxt[0]) {
                    mcode_question_item *qi = &pq->items[0];
                    const char *qid = jstr(params, "id");
                    const char *hdr = jstr(params, "header");
                    snprintf(qi->id, sizeof qi->id, "%s", (qid && qid[0]) ? qid : "q0");
                    if (hdr && hdr[0]) snprintf(qi->header, sizeof qi->header, "%s", hdr);
                    snprintf(qi->question, sizeof qi->question, "%s", qtxt);
                    yyjson_val *ms_v = yyjson_obj_get(params, "multiSelect");
                    if (!ms_v) ms_v = yyjson_obj_get(params, "multi_select");
                    qi->multi_select = yyjson_is_bool(ms_v) && yyjson_get_bool(ms_v);
                    yyjson_val *ao_v = yyjson_obj_get(params, "allowOther");
                    qi->allow_other = yyjson_is_bool(ao_v) ? yyjson_get_bool(ao_v) : true;
                    yyjson_val *opts = yyjson_obj_get(params, "options");
                    if (yyjson_is_arr(opts)) {
                        size_t oi, omax;
                        yyjson_val *ov;
                        yyjson_arr_foreach(opts, oi, omax, ov) {
                            if (qi->option_count >= MCODE_MAX_QUESTION_OPTIONS) break;
                            const char *olbl = yyjson_is_str(ov) ? yyjson_get_str(ov) : jstr(ov, "label");
                            if (!olbl || !olbl[0]) olbl = jstr(ov, "title");
                            const char *odesc = yyjson_is_obj(ov) ? jstr(ov, "description") : NULL;
                            if (olbl && olbl[0]) {
                                mcode_question_option *qo = &qi->options[qi->option_count++];
                                snprintf(qo->label, sizeof qo->label, "%s", olbl);
                                if (odesc && odesc[0]) {
                                    snprintf(qo->description, sizeof qo->description, "%s", odesc);
                                }
                            }
                        }
                    }
                    pq->active = true;
                    pq->count = 1;
                    parsed = true;
                }
            }
        }
        if (parsed) {
            mcode_mutex_lock(&run->mu);
            run->question_pending = true;
            run->question_kind = QUESTION_KIND_AGY;
            if (yyjson_is_str(id_val)) {
                run->question_rpc_id_is_str = true;
                snprintf(run->question_rpc_id_str, sizeof run->question_rpc_id_str,
                         "%s", yyjson_get_str(id_val));
            } else {
                run->question_rpc_id_is_str = false;
                run->question_rpc_id_num = yyjson_get_sint(id_val);
            }
            free(run->question_payload_json);
            run->question_payload_json = NULL;
            mcode_mutex_unlock(&run->mu);
            emit_question_request_ev(run, pq);
            free(pq);
            return;
        }
        free(pq);
    }

    /* Reply with JSON-RPC MethodNotFound to any unrecognized server request carrying an id
     * so the ACP server never hangs waiting for a response. */
    if (id_val && !yyjson_is_null(id_val)) {
        yyjson_mut_doc *rdoc = yyjson_mut_doc_new(NULL);
        if (rdoc) {
            yyjson_mut_val *rr = yyjson_mut_obj(rdoc);
            yyjson_mut_doc_set_root(rdoc, rr);
            yyjson_mut_obj_add_str(rdoc, rr, "jsonrpc", "2.0");
            yyjson_mut_val *id_copy = yyjson_val_mut_copy(rdoc, id_val);
            if (id_copy) yyjson_mut_obj_add_val(rdoc, rr, "id", id_copy);
            yyjson_mut_val *er = yyjson_mut_obj(rdoc);
            yyjson_mut_obj_add_int(rdoc, er, "code", -32601);
            yyjson_mut_obj_add_str(rdoc, er, "message", "Unsupported client request");
            yyjson_mut_obj_add_val(rdoc, rr, "error", er);
            send_json_doc_run(run, rdoc);
            yyjson_mut_doc_free(rdoc);
        }
        return;
    }

    if (strcmp(method, "session/update") != 0) return;
    yyjson_val *upd = yyjson_is_obj(params) ? yyjson_obj_get(params, "update") : NULL;
    if (!yyjson_is_obj(upd)) return;
    const char *su = jstr(upd, "sessionUpdate");
    if (!su) return;

    if (strcmp(su, "available_commands_update") == 0) {
        yyjson_val *arr = yyjson_obj_get(upd, "availableCommands");
        if (yyjson_is_arr(arr)) {
            mcode_provider_cmd *parsed = calloc(MCODE_MAX_PROVIDER_COMMANDS, sizeof *parsed);
            if (parsed) {
                int cnt = parse_agy_commands_val(arr, parsed, MCODE_MAX_PROVIDER_COMMANDS);
                agent_ev *ev = calloc(1, sizeof *ev);
                if (ev) {
                    ev->kind = EV_PROVIDER_COMMANDS;
                    ev->provider_cmds = parsed;
                    ev->int_a = cnt;
                    push_ev(run, ev);
                } else {
                    free(parsed);
                }
            }
        }
        return;
    }

    if (!run->rpc_prompt_sent) return;

    if (strcmp(su, "agent_message_chunk") == 0) {
        yyjson_val *content = yyjson_obj_get(upd, "content");
        const char *txt = jstr(content, "text");
        if (txt && txt[0]) {
            run->streamed_text_deltas = true;
            emit_simple(run, EV_REASONING_DONE, NULL);
            emit_simple(run, EV_TEXT_DELTA, txt);
            emit_simple(run, EV_STATUS, "Responding...");
        } else if (yyjson_is_obj(content)) {
            emit_json_image_content(run, content, "acp");
        }
    } else if (strcmp(su, "agent_thought_chunk") == 0) {
        yyjson_val *content = yyjson_obj_get(upd, "content");
        const char *txt = jstr(content, "text");
        if (txt && txt[0]) {
            run->streamed_thinking_deltas = true;
            emit_simple(run, EV_REASONING_DELTA, txt);
            emit_simple(run, EV_STATUS, "Thinking...");
        }
    } else if (strcmp(su, "tool_call") == 0 || strcmp(su, "tool_call_update") == 0) {
        bool is_update = (strcmp(su, "tool_call_update") == 0);
        const char *tid = jstr(upd, "toolCallId");
        const char *tname = jstr(upd, "name");
        const char *tc_title = jstr(upd, "title");
        if (!tname || !tname[0]) {
            tname = (tc_title && tc_title[0]) ? tc_title : (is_update ? NULL : "tool");
        }
        if (!tid || !tid[0]) tid = (tname && tname[0]) ? tname : "tool";
        const char *status = jstr(upd, "status");
        yyjson_val *raw_in = yyjson_obj_get(upd, "rawInput");
        if (!raw_in) raw_in = yyjson_obj_get(upd, "args");

        char detail[256] = "";
        summarize_tool_input(raw_in, detail, sizeof detail);
        if (!detail[0] && tc_title && tc_title[0] && (!tname || strcmp(tc_title, tname) != 0)) {
            mcode_utf8_copy(detail, sizeof detail, tc_title);
        }
        char *inp_json = stringify_json_val(raw_in);
        if (!is_update) emit_simple(run, EV_REASONING_DONE, NULL);
        emit_tool_start(run, tid, tname, detail, inp_json ? inp_json : "");
        free(inp_json);

        bool done = status && (strcmp(status, "completed") == 0 || strcmp(status, "failed") == 0);
        bool failed = status && strcmp(status, "failed") == 0;
        if (done) {
            char *out_s = extract_acp_tool_output(upd);
            emit_tool_result(run, tid, out_s ? out_s : "", failed);
            free(out_s);
            if (!failed) {
                yyjson_val *tc_content = yyjson_obj_get(upd, "content");
                if (yyjson_is_arr(tc_content)) {
                    size_t ci, cmax;
                    yyjson_val *citem;
                    yyjson_arr_foreach(tc_content, ci, cmax, citem) {
                        if (!emit_json_image_content(run, citem, tid)) {
                            yyjson_val *inner = yyjson_is_obj(citem) ? yyjson_obj_get(citem, "content") : NULL;
                            emit_json_image_content(run, inner, tid);
                        }
                    }
                }
                /* Surface Antigravity Plan-mode implementation_plan.md artifact as a Proposed Plan card */
                const char *wpath = jstr(raw_in, "Path");
                if (!wpath) wpath = jstr(raw_in, "path");
                if (!wpath) {
                    yyjson_val *locs = yyjson_obj_get(upd, "locations");
                    if (yyjson_is_arr(locs)) {
                        yyjson_val *l0 = yyjson_arr_get_first(locs);
                        wpath = jstr(l0, "path");
                    }
                }
                if (!wpath && detail[0]) wpath = detail;
                if (wpath && strstr(wpath, "implementation_plan.md") != NULL &&
                    (strcmp(tname, "write_file") == 0 || strcmp(tname, "edit_file") == 0 ||
                     strstr(wpath, "/antigravity") != NULL)) {
                    const char *plan_txt = jstr(raw_in, "Content");
                    if (!plan_txt) plan_txt = jstr(raw_in, "content");
                    if (plan_txt && plan_txt[0]) {
                        emit_simple(run, EV_PLAN_SET, plan_txt);
                    } else {
                        FILE *pf = fopen(wpath, "rb");
                        if (pf) {
                            if (fseek(pf, 0, SEEK_END) == 0) {
                                long sz = ftell(pf);
                                if (sz > 0 && sz <= 256 * 1024 && fseek(pf, 0, SEEK_SET) == 0) {
                                    char *buf = malloc((size_t)sz + 1);
                                    if (buf) {
                                        size_t nr = fread(buf, 1, (size_t)sz, pf);
                                        buf[nr] = '\0';
                                        if (nr > 0) emit_simple(run, EV_PLAN_SET, buf);
                                        free(buf);
                                    }
                                }
                            }
                            fclose(pf);
                        }
                    }
                }
            }
        } else if (status && strcmp(status, "pending") == 0) {
            emit_simple(run, EV_STATUS, "Waiting for approval...");
        } else {
            char st[160];
            if (detail[0]) snprintf(st, sizeof st, "%s: %s", tname, detail);
            else snprintf(st, sizeof st, "Running %s...", tname);
            emit_simple(run, EV_STATUS, st);
        }
    } else if (strcmp(su, "plan") == 0) {
        yyjson_val *entries = yyjson_obj_get(upd, "entries");
        if (yyjson_is_arr(entries)) {
            mcode_plan_step steps[MCODE_MAX_PLAN_STEPS];
            int sc = 0;
            size_t ei, emax;
            yyjson_val *ev_item;
            yyjson_arr_foreach(entries, ei, emax, ev_item) {
                if (sc >= MCODE_MAX_PLAN_STEPS || !yyjson_is_obj(ev_item)) continue;
                const char *ct = jstr(ev_item, "content");
                const char *st = jstr(ev_item, "status");
                if (!ct || !ct[0]) continue;
                memset(&steps[sc], 0, sizeof steps[sc]);
                mcode_utf8_copy(steps[sc].title, sizeof steps[sc].title, ct);
                steps[sc].status = parse_plan_step_status(st);
                ++sc;
            }
            emit_plan_update_ev(run, "Plan", steps, sc);
        }
    } else if (strcmp(su, "current_mode_update") == 0) {
        const char *mid = jstr(upd, "currentModeId");
        if (!mid) mid = jstr(upd, "modeId");
        if (mid && mid[0]) {
            char msg[128];
            snprintf(msg, sizeof msg, "Mode changed to %s", mid);
            emit_notice_ev(run, msg, CUI_TONE_INFO);
        }
    } else if (strcmp(su, "usage_update") == 0) {
        int64_t used = ji64(upd, "used");
        int64_t size = ji64(upd, "size");
        if (used > 0 || size > 0) {
            emit_usage_ev(run, 0, 0, 0, used, size, 0.0, false);
        }
    }
}

static void handle_line(mcode_agent_run *run, const char *line, bool is_stderr) {
    if (!run || !line) return;
    /* Trim trailing \r */
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) --len;
    if (len == 0) return;

    char *copy = malloc(len + 1);
    if (!copy) return;
    memcpy(copy, line, len);
    copy[len] = '\0';

    if (is_stderr) {
        /* Surface meaningful stderr lines and keep a compact tail for non-zero exits */
        const char *p = copy;
        while (*p && isspace((unsigned char)*p)) ++p;
        if (*p) {
            if (run->stderr_tail.len < 2048) {
                if (run->stderr_tail.len > 0) mcode_str_append_cstr(&run->stderr_tail, "\n");
                mcode_str_append_cstr(&run->stderr_tail, p);
            }
            /* Structured RPC servers report errors via JSON-RPC; avoid surfacing
             * internal tracing logs (e.g. Codex router rejection logs) as fatal turn errors. */
            if (run->proto != AGENT_PROTO_CODEX_RPC && run->proto != AGENT_PROTO_AGY_ACP) {
                if (strstr(p, "Error") || strstr(p, "error") || strstr(p, "FATAL") || strstr(p, "not found")) {
                    emit_simple(run, EV_ERROR, p);
                }
            }
        }
        free(copy);
        return;
    }

    /* Try parsing as JSON object */
    const char *trim = copy;
    while (*trim && isspace((unsigned char)*trim)) ++trim;
    if (*trim == '{') {
        yyjson_doc *doc = yyjson_read(trim, strlen(trim), 0);
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            if (yyjson_is_obj(root)) {
                if (run->proto == AGENT_PROTO_CODEX_RPC) {
                    parse_codex_rpc_json(run, root);
                } else if (run->proto == AGENT_PROTO_AGY_ACP) {
                    parse_agy_acp_json(run, root);
                } else {
                    parse_claude_json(run, root);
                }
            }
            yyjson_doc_free(doc);
            free(copy);
            return;
        }
    }

    /* Ignore non-JSON chatter on stdout for structured JSON-RPC servers */
    if (run->proto == AGENT_PROTO_CODEX_RPC || run->proto == AGENT_PROTO_AGY_ACP) {
        free(copy);
        return;
    }

    /* Plain text fallback */
    emit_simple(run, EV_TEXT_DELTA, copy);
    emit_simple(run, EV_TEXT_DELTA, "\n");
    free(copy);
}

static void on_proc_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    mcode_agent_run *run = (mcode_agent_run *)user;
    mcode_str *buf = is_stderr ? &run->err_line : &run->out_line;

    size_t pos = 0;
    while (pos < len) {
        const char *nl = memchr(data + pos, '\n', len - pos);
        if (!nl) {
            mcode_str_append(buf, data + pos, len - pos);
            break;
        }
        size_t chunk = (size_t)(nl - (data + pos));
        if (chunk > 0) mcode_str_append(buf, data + pos, chunk);
        handle_line(run, mcode_str_cstr(buf), is_stderr);
        if (buf->cap > 64 * 1024) {
            mcode_str_free(buf);
        } else {
            mcode_str_clear(buf);
        }
        pos += chunk + 1;
    }
}

static void on_proc_exit(int exit_code, bool killed, void *user) {
    mcode_agent_run *run = (mcode_agent_run *)user;
    if (run->out_line.len > 0) {
        handle_line(run, mcode_str_cstr(&run->out_line), false);
        mcode_str_clear(&run->out_line);
    }
    if (run->err_line.len > 0) {
        handle_line(run, mcode_str_cstr(&run->err_line), true);
        mcode_str_clear(&run->err_line);
    }
    flush_unsent_live_steers(run);
    mcode_mutex_lock(&run->mu);
    bool clean_rpc_done = run->rpc_turn_done;
    bool steer_int = run->steer_interrupting;
    mcode_mutex_unlock(&run->mu);
    if (clean_rpc_done || steer_int) {
        exit_code = 0;
        killed = false;
    }

    agent_ev *ev = calloc(1, sizeof *ev);
    if (ev) {
        ev->kind = EV_DONE;
        ev->int_a = exit_code;
        ev->flag = killed;
        ev->flag_b = steer_int;
        if (exit_code != 0 && !killed && !steer_int && run->stderr_tail.len > 0) {
            ev->text = dup_or_null(mcode_str_cstr(&run->stderr_tail));
        }
        push_ev(run, ev);
    }
    mcode_mutex_lock(&run->mu);
    run->finished = true;
    mcode_mutex_unlock(&run->mu);
}

static void merge_provider_quota(mcode_provider_quota *dst, const mcode_provider_quota *src) {
    if (!dst || !src) return;
    if (src->auth_checked) {
        dst->auth_checked = true;
        dst->logged_in = src->logged_in;
        if (src->auth_method[0]) {
            snprintf(dst->auth_method, sizeof dst->auth_method, "%s", src->auth_method);
        }
    }
    if (src->plan[0]) snprintf(dst->plan, sizeof dst->plan, "%s", src->plan);
    if (src->primary.available) dst->primary = src->primary;
    if (src->secondary.available) dst->secondary = src->secondary;
    if (src->group_count > 0) {
        int n = src->group_count;
        if (n > MCODE_MAX_QUOTA_GROUPS) n = MCODE_MAX_QUOTA_GROUPS;
        memcpy(dst->groups, src->groups, (size_t)n * sizeof dst->groups[0]);
        dst->group_count = n;
    }
    if (src->reset_credits_checked) {
        dst->reset_credits_checked = true;
        dst->reset_credits_available = src->reset_credits_available;
        int n = src->reset_credit_count;
        if (n < 0) n = 0;
        if (n > MCODE_MAX_RESET_CREDITS) n = MCODE_MAX_RESET_CREDITS;
        if (n > 0) {
            memcpy(dst->reset_credits, src->reset_credits, (size_t)n * sizeof dst->reset_credits[0]);
        }
        dst->reset_credit_count = n;
    }
    if (src->has_credits || src->unlimited_credits || src->credits_balance[0]) {
        dst->has_credits = src->has_credits;
        dst->unlimited_credits = src->unlimited_credits;
        if (src->credits_balance[0]) {
            snprintf(dst->credits_balance, sizeof dst->credits_balance, "%s", src->credits_balance);
        }
    }
    if (src->account_today_tokens > 0) dst->account_today_tokens = src->account_today_tokens;
    if (src->account_lifetime_tokens > 0) dst->account_lifetime_tokens = src->account_lifetime_tokens;
    if (src->account_cost_usd > 0.0) dst->account_cost_usd = src->account_cost_usd;
    if (src->current_streak_days > 0) dst->current_streak_days = src->current_streak_days;
    if (src->available || dst->primary.available || dst->secondary.available || dst->group_count > 0) {
        dst->available = true;
        dst->error[0] = '\0';
        if (src->updated_mono > 0.0) dst->updated_mono = src->updated_mono;
        if (src->updated_epoch > 0) dst->updated_epoch = src->updated_epoch;
    }
}

static void maybe_scroll_bottom(mcode_thread *thread, int frames) {
    if (!thread) return;
    if (thread->scroll_at_bottom || !thread->has_scroll_y) {
        if (thread->scroll_to_bottom_frames < frames) {
            thread->scroll_to_bottom_frames = frames;
        }
    }
}

static void apply_event(mcode_thread *thread, mcode_turn *turn,
                        mcode_usage_tracker *usage, mcode_command_catalog *commands,
                        const agent_ev *ev) {
    if (!thread || !turn || !ev) return;

    switch (ev->kind) {
    case EV_SESSION:
        if (ev->text && ev->text[0]) {
            snprintf(thread->session_id, sizeof thread->session_id, "%s", ev->text);
            thread->session_fork_pending = false;
            thread->fork_last_turn_id[0] = '\0';
        }
        break;
    case EV_TURN_ID:
        if (ev->text && ev->text[0]) {
            snprintf(turn->provider_turn_id, sizeof turn->provider_turn_id, "%s", ev->text);
        }
        break;
    case EV_SESSION_REVERTED:
        thread->revert_before_turn_id[0] = '\0';
        break;
    case EV_TEXT_DELTA: {
        if (!ev->text || !ev->text[0]) break;
        mcode_turn_finish_reasoning(turn);
        mcode_block *b = (turn->block_count > 0 &&
                          turn->blocks[turn->block_count - 1].kind == MCODE_BLOCK_TEXT)
            ? &turn->blocks[turn->block_count - 1]
            : mcode_turn_add_block(turn, MCODE_BLOCK_TEXT);
        if (b) mcode_str_append_cstr(&b->text, ev->text);
        maybe_scroll_bottom(thread, 2);
        break;
    }
    case EV_REASONING_DELTA: {
        if (!ev->text || !ev->text[0]) break;
        mcode_block *b = (turn->block_count > 0 &&
                          turn->blocks[turn->block_count - 1].kind == MCODE_BLOCK_REASONING &&
                          turn->blocks[turn->block_count - 1].thinking)
            ? &turn->blocks[turn->block_count - 1]
            : NULL;
        if (!b) {
            mcode_turn_finish_reasoning(turn);
            b = mcode_turn_add_block(turn, MCODE_BLOCK_REASONING);
        }
        if (b) {
            b->thinking = true;
            mcode_str_append_cstr(&b->text, ev->text);
            b->duration_sec = (float)(mcode_now_mono() - b->started_mono);
        }
        maybe_scroll_bottom(thread, 2);
        break;
    }
    case EV_REASONING_DONE:
        mcode_turn_finish_reasoning(turn);
        break;
    case EV_TOOL_START: {
        mcode_block *b = (ev->tool_id && ev->tool_id[0]) ? mcode_turn_find_tool(turn, ev->tool_id) : NULL;
        if (!b) {
            mcode_turn_finish_reasoning(turn);
            b = mcode_turn_add_block(turn, MCODE_BLOCK_TOOL);
            if (!b) break;
            b->status = CUI_TASK_RUNNING;
        }
        if (ev->tool_id && ev->tool_id[0]) mcode_utf8_copy(b->tool_id, sizeof b->tool_id, ev->tool_id);
        if (ev->tool_name && ev->tool_name[0]) {
            mcode_utf8_copy(b->tool_name, sizeof b->tool_name, ev->tool_name);
        } else if (!b->tool_name[0]) {
            snprintf(b->tool_name, sizeof b->tool_name, "tool");
        }
        if (ev->tool_detail && ev->tool_detail[0]) {
            mcode_utf8_copy(b->tool_detail, sizeof b->tool_detail, ev->tool_detail);
        }
        if (ev->text && ev->text[0]) mcode_str_set(&b->input, ev->text);
        maybe_scroll_bottom(thread, 2);
        break;
    }
    case EV_TOOL_INPUT_DELTA: {
        mcode_block *b = (ev->tool_id && ev->tool_id[0]) ? mcode_turn_find_tool(turn, ev->tool_id) : NULL;
        if (b && ev->text) mcode_str_append_cstr(&b->input, ev->text);
        break;
    }
    case EV_TOOL_OUTPUT_DELTA: {
        mcode_block *b = (ev->tool_id && ev->tool_id[0]) ? mcode_turn_find_tool(turn, ev->tool_id) : NULL;
        if (b && ev->text && ev->text[0]) {
            /* Cap live streaming tool output at 256 KB to keep UI responsive */
            const size_t k_max_out = 256 * 1024;
            if (b->output.len < k_max_out) {
                size_t add = strlen(ev->text);
                if (add > k_max_out - b->output.len) {
                    add = mcode_utf8_truncate_len(ev->text, k_max_out - b->output.len);
                }
                if (add > 0) mcode_str_append(&b->output, ev->text, add);
            }
        }
        break;
    }
    case EV_TOOL_RESULT: {
        mcode_block *b = (ev->tool_id && ev->tool_id[0]) ? mcode_turn_find_tool(turn, ev->tool_id) : NULL;
        if (!b) {
            /* Match most recent running tool if no ID */
            for (int i = turn->block_count - 1; i >= 0; --i) {
                if (turn->blocks[i].kind == MCODE_BLOCK_TOOL && turn->blocks[i].status == CUI_TASK_RUNNING) {
                    b = &turn->blocks[i];
                    break;
                }
            }
        }
        if (b) {
            bool failed = ev->flag;
            if (failed && mcode_tool_is_benign_probe_failure(b->tool_name,
                                                             mcode_str_cstr(&b->input),
                                                             ev->text ? ev->text : "",
                                                             ev->int_a)) {
                failed = false;
            }
            b->status = failed ? CUI_TASK_FAILED : CUI_TASK_DONE;
            b->duration_sec = (float)(mcode_now_mono() - b->started_mono);
            if (ev->text && ev->text[0]) {
                const size_t k_max_out = 256 * 1024;
                size_t elen = strlen(ev->text);
                size_t keep = elen > k_max_out ? mcode_utf8_truncate_len(ev->text, k_max_out) : elen;
                mcode_str_clear(&b->output);
                mcode_str_append(&b->output, ev->text, keep);
            }
        }
        break;
    }
    case EV_IMAGE: {
        if (!ev->extra_a || !ev->extra_a[0]) break;
        mcode_turn_finish_reasoning(turn);
        if (turn->block_count > 0 &&
            turn->blocks[turn->block_count - 1].kind == MCODE_BLOCK_IMAGE &&
            strcmp(turn->blocks[turn->block_count - 1].image_path, ev->extra_a) == 0) {
            break;
        }
        mcode_block *b = mcode_turn_add_block(turn, MCODE_BLOCK_IMAGE);
        if (b) {
            snprintf(b->image_path, sizeof b->image_path, "%s", ev->extra_a);
            if (ev->text && ev->text[0]) mcode_str_set(&b->text, ev->text);
        }
        maybe_scroll_bottom(thread, 2);
        break;
    }
    case EV_PLAN_UPDATE: {
        free(turn->plan_steps);
        turn->plan_steps = NULL;
        turn->plan_step_count = 0;
        mcode_utf8_copy(turn->plan_title, sizeof turn->plan_title,
                        (ev->text && ev->text[0]) ? ev->text : "Plan");
        if (ev->int_a > 0 && ev->plan_steps) {
            int cnt = ev->int_a > MCODE_MAX_PLAN_STEPS ? MCODE_MAX_PLAN_STEPS : ev->int_a;
            turn->plan_steps = calloc((size_t)cnt, sizeof *turn->plan_steps);
            if (turn->plan_steps) {
                for (int pi = 0; pi < cnt; ++pi) {
                    mcode_utf8_copy(turn->plan_steps[pi].title,
                                    sizeof turn->plan_steps[pi].title, ev->plan_steps[pi].title);
                    mcode_utf8_copy(turn->plan_steps[pi].detail,
                                    sizeof turn->plan_steps[pi].detail, ev->plan_steps[pi].detail);
                    turn->plan_steps[pi].status = ev->plan_steps[pi].status;
                }
                turn->plan_step_count = cnt;
            }
        }
        maybe_scroll_bottom(thread, 2);
        break;
    }
    case EV_PLAN_DELTA: {
        if (!ev->text || !ev->text[0]) break;
        mcode_turn_finish_reasoning(turn);
        mcode_block *b = (turn->block_count > 0 &&
                          turn->blocks[turn->block_count - 1].kind == MCODE_BLOCK_PLAN)
            ? &turn->blocks[turn->block_count - 1]
            : mcode_turn_add_block(turn, MCODE_BLOCK_PLAN);
        if (b) mcode_str_append_cstr(&b->text, ev->text);
        maybe_scroll_bottom(thread, 2);
        break;
    }
    case EV_PLAN_SET: {
        if (!ev->text || !ev->text[0]) break;
        mcode_turn_finish_reasoning(turn);
        mcode_block *b = (turn->block_count > 0 &&
                          turn->blocks[turn->block_count - 1].kind == MCODE_BLOCK_PLAN)
            ? &turn->blocks[turn->block_count - 1]
            : mcode_turn_add_block(turn, MCODE_BLOCK_PLAN);
        if (b) mcode_str_set(&b->text, ev->text);
        maybe_scroll_bottom(thread, 2);
        break;
    }
    case EV_NOTICE: {
        if (!ev->text || !ev->text[0]) break;
        mcode_turn_finish_reasoning(turn);
        if (turn->block_count > 0 &&
            turn->blocks[turn->block_count - 1].kind == MCODE_BLOCK_NOTICE &&
            strcmp(mcode_str_cstr(&turn->blocks[turn->block_count - 1].text), ev->text) == 0) {
            break;
        }
        mcode_block *b = mcode_turn_add_block(turn, MCODE_BLOCK_NOTICE);
        if (b) {
            mcode_str_set(&b->text, ev->text);
            b->notice_tone = (cui_tone)ev->int_a;
        }
        maybe_scroll_bottom(thread, 2);
        break;
    }
    case EV_APPROVAL_REQUEST: {
        mcode_turn_finish_reasoning(turn);
        mcode_pending_approval *pa = &thread->pending_approval;
        memset(pa, 0, sizeof *pa);
        pa->active = true;
        if (ev->text) mcode_utf8_copy(pa->title, sizeof pa->title, ev->text);
        if (ev->tool_name) mcode_utf8_copy(pa->tool_name, sizeof pa->tool_name, ev->tool_name);
        if (ev->tool_detail) mcode_utf8_copy(pa->command, sizeof pa->command, ev->tool_detail);
        if (ev->extra_a) mcode_utf8_copy(pa->reason, sizeof pa->reason, ev->extra_a);
        if (ev->extra_b) mcode_utf8_copy(pa->details, sizeof pa->details, ev->extra_b);
        pa->can_allow_session = ev->flag;
        thread->scroll_to_bottom_frames = 3;
        break;
    }
    case EV_APPROVAL_CLEAR:
        memset(&thread->pending_approval, 0, sizeof thread->pending_approval);
        break;
    case EV_QUESTION_REQUEST:
        mcode_turn_finish_reasoning(turn);
        if (ev->question) {
            thread->pending_question = *ev->question;
            thread->pending_question.active = true;
            thread->scroll_to_bottom_frames = 3;
        }
        break;
    case EV_QUESTION_CLEAR:
        memset(&thread->pending_question, 0, sizeof thread->pending_question);
        break;
    case EV_STATUS:
        if (ev->text && ev->text[0]) {
            mcode_utf8_copy(thread->status_text, sizeof thread->status_text, ev->text);
        }
        break;
    case EV_USAGE:
        if (ev->flag) {
            if (ev->tok_in > 0) turn->input_tokens = ev->tok_in;
            if (ev->tok_out > 0) turn->output_tokens = ev->tok_out;
            if (ev->tok_cached > 0) turn->cached_tokens = ev->tok_cached;
        } else {
            turn->input_tokens += ev->tok_in;
            turn->output_tokens += ev->tok_out;
            turn->cached_tokens += ev->tok_cached;
        }
        if (ev->tok_ctx > 0) turn->context_tokens = ev->tok_ctx;
        if (ev->tok_ctx_win > 0) turn->context_window = ev->tok_ctx_win;
        if (ev->dbl_a > 0.0) turn->cost_usd = ev->dbl_a;
        break;
    case EV_RATE_LIMIT:
        if (usage && ev->quota && thread->agent >= 0 && thread->agent < APP_AGENT_COUNT) {
            merge_provider_quota(&usage->quotas[thread->agent], ev->quota);
        }
        break;
    case EV_PROVIDER_COMMANDS:
        if (commands && thread->agent >= 0 && thread->agent < APP_AGENT_COUNT) {
            mcode_command_catalog_set(commands, thread->agent, thread->workdir,
                                      ev->provider_cmds, ev->int_a);
        }
        break;
    case EV_STEER_REJECTED:
        if ((ev->text && ev->text[0]) || ev->images.count > 0) {
            const char *ev_txt = ev->text ? ev->text : "";
            /* Remove matching optimistic inline steer block even if streamed blocks arrived after it */
            for (int i = turn->block_count - 1; i >= 0; --i) {
                mcode_block *blk = &turn->blocks[i];
                if (blk->kind == MCODE_BLOCK_STEER &&
                    strcmp(mcode_str_cstr(&blk->text), ev_txt) == 0 &&
                    blk->images.count == ev->images.count) {
                    mcode_str_free(&blk->text);
                    mcode_str_free(&blk->input);
                    mcode_str_free(&blk->output);
                    mcode_image_list_free(&blk->images);
                    if (i + 1 < turn->block_count) {
                        memmove(&turn->blocks[i], &turn->blocks[i + 1],
                                (size_t)(turn->block_count - i - 1) * sizeof turn->blocks[0]);
                    }
                    turn->block_count--;
                    break;
                }
            }
            if (ev_txt[0]) {
                if (thread->steer_pending && thread->pending_steer.len > 0) {
                    mcode_str_append_cstr(&thread->pending_steer, "\n\n");
                    mcode_str_append_cstr(&thread->pending_steer, ev_txt);
                } else {
                    mcode_str_set(&thread->pending_steer, ev_txt);
                }
            }
            if (ev->images.count > 0) {
                if (!thread->steer_pending) mcode_image_list_clear(&thread->pending_steer_images);
                mcode_image_list_append_from(&thread->pending_steer_images,
                                             (const char *const *)ev->images.items, ev->images.count);
            }
            thread->steer_pending = true;
            snprintf(thread->status_text, sizeof thread->status_text, "Steer queued next...");
        }
        break;
    case EV_ERROR: {
        if (ev->text && ev->text[0]) {
            mcode_turn_finish_reasoning(turn);
            const char *new_norm = ev->text;
            while (*new_norm == ' ' || *new_norm == '\t') ++new_norm;
            bool new_has_prefix = false;
            if ((strncmp(new_norm, "error:", 6) == 0 || strncmp(new_norm, "Error:", 6) == 0)) {
                new_has_prefix = true;
                new_norm += 6;
                while (*new_norm == ' ' || *new_norm == '\t') ++new_norm;
            }
            size_t new_nlen = strlen(new_norm);

            /* Deduplicate when both stderr ("error: ...") and stdout JSON report the same error. */
            mcode_block *dup = NULL;
            for (int i = turn->block_count - 1; i >= 0; --i) {
                if (turn->blocks[i].kind != MCODE_BLOCK_ERROR) continue;
                const char *old_s = mcode_str_cstr(&turn->blocks[i].text);
                const char *old_norm = old_s;
                while (*old_norm == ' ' || *old_norm == '\t') ++old_norm;
                bool old_has_prefix = false;
                if ((strncmp(old_norm, "error:", 6) == 0 || strncmp(old_norm, "Error:", 6) == 0)) {
                    old_has_prefix = true;
                    old_norm += 6;
                    while (*old_norm == ' ' || *old_norm == '\t') ++old_norm;
                }
                size_t old_nlen = strlen(old_norm);
                if (old_nlen > 0 && new_nlen > 0 &&
                    (strcmp(old_norm, new_norm) == 0 ||
                     (new_nlen > old_nlen && strncmp(new_norm, old_norm, old_nlen) == 0) ||
                     (old_nlen > new_nlen && strncmp(old_norm, new_norm, new_nlen) == 0))) {
                    dup = &turn->blocks[i];
                    if (new_nlen > old_nlen || (new_nlen == old_nlen && old_has_prefix && !new_has_prefix)) {
                        mcode_str_set(&dup->text, ev->text);
                    }
                }
                break;
            }
            if (!dup) {
                mcode_block *b = mcode_turn_add_block(turn, MCODE_BLOCK_ERROR);
                if (b) mcode_str_set(&b->text, ev->text);
            }
            turn->failed = true;
            maybe_scroll_bottom(thread, 2);
        }
        break;
    }
    case EV_DONE: {
        turn->running = false;
        memset(&thread->pending_approval, 0, sizeof thread->pending_approval);
        /* Keep unanswered async questions across clean turn completion so the user can still answer. */
        if (!thread->pending_question.is_async || ev->flag || ev->flag_b || thread->stop_requested) {
            memset(&thread->pending_question, 0, sizeof thread->pending_question);
        }
        turn->duration_sec = (float)(mcode_now_mono() - turn->started_mono);
        /* Finalize any still-running blocks */
        for (int i = 0; i < turn->block_count; ++i) {
            mcode_block *b = &turn->blocks[i];
            if (b->kind == MCODE_BLOCK_REASONING && b->thinking) {
                b->thinking = false;
                b->duration_sec = (float)(mcode_now_mono() - b->started_mono);
            } else if (b->kind == MCODE_BLOCK_TOOL && b->status == CUI_TASK_RUNNING) {
                if (ev->flag_b) {
                    b->status = CUI_TASK_SKIPPED;
                } else {
                    b->status = (ev->flag || ev->int_a != 0) ? CUI_TASK_FAILED : CUI_TASK_DONE;
                }
                b->duration_sec = (float)(mcode_now_mono() - b->started_mono);
            }
        }
        if (ev->flag_b) {
            snprintf(thread->status_text, sizeof thread->status_text, "Steered");
        } else if (ev->flag) {
            snprintf(thread->status_text, sizeof thread->status_text, "Stopped");
        } else if (ev->int_a != 0) {
            turn->failed = true;
            snprintf(thread->status_text, sizeof thread->status_text, "Exited (%d)", ev->int_a);
            bool has_err = false;
            for (int i = 0; i < turn->block_count; ++i) {
                if (turn->blocks[i].kind == MCODE_BLOCK_ERROR) { has_err = true; break; }
            }
            if (!has_err) {
                char msg[256];
                if (ev->text && ev->text[0]) {
                    snprintf(msg, sizeof msg, "%s", ev->text);
                } else {
                    snprintf(msg, sizeof msg, "Agent exited with code %d.", ev->int_a);
                }
                mcode_block *b = mcode_turn_add_block(turn, MCODE_BLOCK_ERROR);
                if (b) mcode_str_set(&b->text, msg);
            }
        } else {
            snprintf(thread->status_text, sizeof thread->status_text, "Done");
        }
        thread->updated_at = mcode_now_epoch();
        break;
    }
    }
}

void mcode_agent_detect_clis(const app_settings *settings, mcode_cli_status *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    const char *names[APP_AGENT_COUNT] = {
        (settings && settings->mcode.claude_bin[0]) ? settings->mcode.claude_bin : "claude",
        (settings && settings->mcode.codex_bin[0])  ? settings->mcode.codex_bin  : "codex",
        (settings && settings->mcode.agy_bin[0])    ? settings->mcode.agy_bin    : "agy",
    };
    for (int i = 0; i < APP_AGENT_COUNT; ++i) {
        out->available[i] = mcode_find_executable(names[i], out->resolved_path[i],
                                                  sizeof out->resolved_path[i]);
    }
}

/* ---- Model catalog & dynamic CLI model discovery ---- */

struct mcode_model_fetch {
    mcode_proc *proc;
    mcode_mutex mu;
    mcode_str stdout_buf;
    mcode_str out_line;
    double started_mono;
    bool timed_out;
    bool got_models;
    bool finished;
    int exit_code;
    mcode_model_option parsed[MCODE_MAX_MODELS_PER_AGENT];
    int parsed_count;
    char parsed_default[APP_MODEL_NAME_MAX];
};

static void set_model_opt(mcode_model_option *opt, const char *id, const char *label, const char *detail) {
    memset(opt, 0, sizeof *opt);
    snprintf(opt->id, sizeof opt->id, "%s", id ? id : "");
    snprintf(opt->label, sizeof opt->label, "%s", (label && label[0]) ? label : (id ? id : ""));
    snprintf(opt->detail, sizeof opt->detail, "%s", detail ? detail : "");
}

static void load_claude_default_models(mcode_model_catalog *cat) {
    static const struct { const char *id, *label, *detail; } k_claude[] = {
        { "opus",   "Claude Opus",   "Most capable model for complex reasoning and architecture" },
        { "sonnet", "Claude Sonnet", "Balanced everyday coding and implementation model" },
        { "haiku",  "Claude Haiku",  "Fast, lightweight model for quick edits and questions" },
        { "fable",  "Claude Fable",  "Latest Claude Fable alias" },
    };
    static const char *const k_claude_efforts[] = { "low", "medium", "high", "xhigh", "max" };
    int n = 0;
    for (size_t i = 0; i < sizeof k_claude / sizeof k_claude[0] && n < MCODE_MAX_MODELS_PER_AGENT; ++i) {
        mcode_model_option *opt = &cat->items[APP_AGENT_CLAUDE][n++];
        set_model_opt(opt, k_claude[i].id, k_claude[i].label, k_claude[i].detail);
        opt->context_window = 200000;
        for (size_t j = 0; j < sizeof k_claude_efforts / sizeof k_claude_efforts[0]; ++j) {
            snprintf(opt->efforts[opt->effort_count++], sizeof opt->efforts[0], "%s", k_claude_efforts[j]);
        }
    }
    cat->count[APP_AGENT_CLAUDE] = n;
}

static void load_codex_fallback_models(mcode_model_catalog *cat) {
    static const struct { const char *id, *label, *detail; } k_codex[] = {
        { "gpt-5.4",       "GPT-5.4",       "Frontier coding and reasoning model" },
        { "gpt-5.3-codex", "GPT-5.3-Codex", "Agentic coding model" },
        { "o3",            "o3",            "Deep reasoning model" },
        { "o4-mini",       "o4-mini",       "Fast, affordable reasoning model" },
    };
    static const char *const k_codex_efforts[] = { "low", "medium", "high", "xhigh" };
    int n = 0;
    for (size_t i = 0; i < sizeof k_codex / sizeof k_codex[0] && n < MCODE_MAX_MODELS_PER_AGENT; ++i) {
        mcode_model_option *opt = &cat->items[APP_AGENT_CODEX][n++];
        set_model_opt(opt, k_codex[i].id, k_codex[i].label, k_codex[i].detail);
        opt->context_window = 272000;
        snprintf(opt->default_effort, sizeof opt->default_effort, "medium");
        for (size_t j = 0; j < sizeof k_codex_efforts / sizeof k_codex_efforts[0]; ++j) {
            snprintf(opt->efforts[opt->effort_count++], sizeof opt->efforts[0], "%s", k_codex_efforts[j]);
        }
    }
    cat->count[APP_AGENT_CODEX] = n;
}

static void load_agy_fallback_models(mcode_model_catalog *cat) {
    static const struct { const char *id, *label, *detail; } k_agy[] = {
        { "gemini-4-neon-low",         "Gemini 4 Neon (Low)",         "gemini-4-neon-low" },
        { "gemini-4-neon-medium",      "Gemini 4 Neon (Medium)",      "gemini-4-neon-medium" },
        { "gemini-4-neon-high",        "Gemini 4 Neon (High)",        "gemini-4-neon-high" },
        { "gemini-4-neon-xhigh",       "Gemini 4 Neon (XHigh)",       "gemini-4-neon-xhigh" },
        { "gemini-4-carbon-low",       "Gemini 4 Carbon (Low)",       "gemini-4-carbon-low" },
        { "gemini-4-carbon-medium",    "Gemini 4 Carbon (Medium)",    "gemini-4-carbon-medium" },
        { "gemini-4-carbon-high",      "Gemini 4 Carbon (High)",      "gemini-4-carbon-high" },
        { "gemini-4-argon-low",        "Gemini 4 Argon (Low)",        "gemini-4-argon-low" },
        { "gemini-4-argon-medium",     "Gemini 4 Argon (Medium)",     "gemini-4-argon-medium" },
        { "gemini-4-argon-high",       "Gemini 4 Argon (High)",       "gemini-4-argon-high" },
        { "gemini-4-hydrogen-low",     "Gemini 4 Hydrogen (Low)",     "gemini-4-hydrogen-low" },
        { "gemini-4-hydrogen-medium",  "Gemini 4 Hydrogen (Medium)",  "gemini-4-hydrogen-medium" },
        { "gemini-4-hydrogen-high",    "Gemini 4 Hydrogen (High)",    "gemini-4-hydrogen-high" },
        { "gemini-4-hydrogen-xhigh",   "Gemini 4 Hydrogen (XHigh)",   "gemini-4-hydrogen-xhigh" },
        { "gemini-3.8-flash-low",      "Gemini 3.8 Flash (Low)",      "gemini-3.8-flash-low" },
        { "gemini-3.8-flash-medium",   "Gemini 3.8 Flash (Medium)",   "gemini-3.8-flash-medium" },
        { "gemini-3.8-flash-high",     "Gemini 3.8 Flash (High)",     "gemini-3.8-flash-high" },
        { "claude-opus-5-5-low",       "Claude Opus 5.5 (Low)",       "claude-opus-5-5-low" },
        { "claude-opus-5-5-medium",    "Claude Opus 5.5 (Medium)",    "claude-opus-5-5-medium" },
        { "claude-opus-5-5-high",      "Claude Opus 5.5 (High)",      "claude-opus-5-5-high" },
        { "claude-sonnet-5-5-low",     "Claude Sonnet 5.5 (Low)",     "claude-sonnet-5-5-low" },
        { "claude-sonnet-5-5-medium",  "Claude Sonnet 5.5 (Medium)",  "claude-sonnet-5-5-medium" },
        { "claude-sonnet-5-5-high",    "Claude Sonnet 5.5 (High)",    "claude-sonnet-5-5-high" },
    };
    int n = 0;
    for (size_t i = 0; i < sizeof k_agy / sizeof k_agy[0] && n < MCODE_MAX_MODELS_PER_AGENT; ++i) {
        set_model_opt(&cat->items[APP_AGENT_AGY][n++],
                      k_agy[i].id, k_agy[i].label, k_agy[i].detail);
    }
    cat->count[APP_AGENT_AGY] = n;
}

int mcode_agent_parse_codex_models_json(const char *json, size_t len,
                                        mcode_model_option *out, int max_out) {
    if (!json || len == 0 || !out || max_out <= 0) return 0;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return 0;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *models = yyjson_is_obj(root) ? yyjson_obj_get(root, "models") : NULL;
    int count = 0;
    if (yyjson_is_arr(models)) {
        size_t idx, max;
        yyjson_val *m;
        yyjson_arr_foreach(models, idx, max, m) {
            if (count >= max_out) break;
            if (!yyjson_is_obj(m)) continue;
            const char *slug = jstr(m, "slug");
            if (!slug || !slug[0]) continue;
            const char *vis = jstr(m, "visibility");
            if (vis && strcmp(vis, "hide") == 0) continue;
            const char *disp = jstr(m, "display_name");
            const char *desc = jstr(m, "description");
            mcode_model_option *opt = &out[count++];
            set_model_opt(opt, slug, (disp && disp[0]) ? disp : slug, desc ? desc : "");
            int64_t cw = ji64(m, "context_window");
            if (cw <= 0) cw = ji64(m, "max_context_window");
            opt->context_window = cw;
            const char *def_eff = jstr(m, "default_reasoning_level");
            if (def_eff && def_eff[0]) {
                snprintf(opt->default_effort, sizeof opt->default_effort, "%s", def_eff);
            }
            yyjson_val *levels = yyjson_obj_get(m, "supported_reasoning_levels");
            if (yyjson_is_arr(levels)) {
                size_t li, lmax;
                yyjson_val *lv;
                yyjson_arr_foreach(levels, li, lmax, lv) {
                    if (opt->effort_count >= MCODE_MAX_EFFORTS_PER_MODEL) break;
                    const char *eff = jstr(lv, "effort");
                    if (eff && eff[0]) {
                        snprintf(opt->efforts[opt->effort_count++], sizeof opt->efforts[0], "%s", eff);
                    }
                }
            }
            yyjson_val *speed_tiers = yyjson_obj_get(m, "additional_speed_tiers");
            if (yyjson_is_arr(speed_tiers)) {
                size_t si, smax;
                yyjson_val *sv;
                yyjson_arr_foreach(speed_tiers, si, smax, sv) {
                    if (yyjson_is_str(sv) && strcmp(yyjson_get_str(sv), "fast") == 0) {
                        opt->supports_fast = true;
                        break;
                    }
                }
            }
            yyjson_val *svc_tiers = yyjson_obj_get(m, "service_tiers");
            if (yyjson_is_arr(svc_tiers)) {
                size_t si, smax;
                yyjson_val *sv;
                yyjson_arr_foreach(svc_tiers, si, smax, sv) {
                    const char *tid = jstr(sv, "id");
                    const char *tname = jstr(sv, "name");
                    if ((tid && (strcmp(tid, "priority") == 0 || strcmp(tid, "fast") == 0)) ||
                        (tname && strcmp(tname, "Fast") == 0)) {
                        opt->supports_fast = true;
                        const char *tdesc = jstr(sv, "description");
                        if (tdesc && tdesc[0]) {
                            snprintf(opt->fast_desc, sizeof opt->fast_desc, "%s", tdesc);
                        }
                        break;
                    }
                }
            }
        }
    }
    yyjson_doc_free(doc);
    return count;
}

static bool is_model_slug_char(unsigned char ch) {
    return isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == ':' || ch == '/';
}

static void strip_ansi_into(const char *src, size_t len, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    size_t w = 0;
    for (size_t i = 0; i < len && w + 1 < cap; ++i) {
        if ((unsigned char)src[i] == 0x1b && i + 1 < len && src[i + 1] == '[') {
            i += 2;
            while (i < len && !((src[i] >= 'A' && src[i] <= 'Z') || (src[i] >= 'a' && src[i] <= 'z'))) {
                ++i;
            }
            continue;
        }
        dst[w++] = src[i];
    }
    dst[w] = '\0';
}

int mcode_agent_parse_agy_models_text(const char *text,
                                      mcode_model_option *out, int max_out) {
    if (!text || !text[0] || !out || max_out <= 0) return 0;
    int count = 0;
    const char *p = text;
    while (*p && count < max_out) {
        const char *nl = strchr(p, '\n');
        size_t line_len = nl ? (size_t)(nl - p) : strlen(p);
        while (line_len > 0 && p[line_len - 1] == '\r') --line_len;
        const char *seg = p;
        size_t seg_len = line_len;
        /* Spinner output precedes the first model line using carriage returns ('\r'). */
        for (size_t i = 0; i < line_len; ++i) {
            if (p[i] == '\r') {
                seg = p + i + 1;
                seg_len = line_len - (i + 1);
            }
        }
        char clean[512];
        strip_ansi_into(seg, seg_len, clean, sizeof clean);

        char *s = clean;
        while (*s && isspace((unsigned char)*s)) ++s;
        size_t clen = strlen(s);
        while (clen > 0 && isspace((unsigned char)s[clen - 1])) s[--clen] = '\0';

        if (clen > 0 && isalnum((unsigned char)s[0])) {
            char *sp = s;
            while (*sp && !isspace((unsigned char)*sp)) ++sp;
            size_t id_len = (size_t)(sp - s);
            bool valid_id = (id_len >= 2 && id_len < APP_MODEL_NAME_MAX);
            for (size_t i = 0; valid_id && i < id_len; ++i) {
                if (!is_model_slug_char((unsigned char)s[i])) valid_id = false;
            }
            /* Skip prose lines such as "Fetching available models..." or "Error: ...".
             * Piped `agy models` separates ID and label with a single '\t'; TTY uses 2+ spaces. */
            if (valid_id && memchr(s, '-', id_len) != NULL && *sp != '\0') {
                bool has_tab = (*sp == '\t');
                char *lbl = sp;
                while (*lbl && isspace((unsigned char)*lbl)) ++lbl;
                if (*lbl && (has_tab || (lbl - sp) >= 2)) {
                    char id_buf[APP_MODEL_NAME_MAX];
                    snprintf(id_buf, sizeof id_buf, "%.*s", (int)id_len, s);
                    set_model_opt(&out[count++], id_buf, lbl, id_buf);
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return count;
}

static void parse_toml_string_val(const char *raw, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!raw) return;
    while (*raw && (*raw == ' ' || *raw == '\t')) ++raw;
    if (*raw == '"' || *raw == '\'') {
        char q = *raw++;
        size_t w = 0;
        while (*raw && *raw != q && *raw != '\r' && *raw != '\n') {
            if (q == '"' && *raw == '\\' && raw[1]) ++raw;
            if (w + 1 < cap) out[w++] = *raw;
            ++raw;
        }
        out[w] = '\0';
    } else {
        size_t w = 0;
        while (*raw && *raw != '#' && *raw != '\r' && *raw != '\n') {
            if (w + 1 < cap) out[w++] = *raw;
            ++raw;
        }
        while (w > 0 && (out[w - 1] == ' ' || out[w - 1] == '\t')) --w;
        out[w] = '\0';
    }
}

void mcode_agent_parse_codex_config_toml(const char *toml,
                                         char *model_out, size_t model_cap,
                                         char *effort_out, size_t effort_cap,
                                         bool *fast_out) {
    if (model_out && model_cap > 0) model_out[0] = '\0';
    if (effort_out && effort_cap > 0) effort_out[0] = '\0';
    if (fast_out) *fast_out = false;
    if (!toml || !toml[0]) return;

    const char *p = toml;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) --len;
        const char *s = p;
        while (len > 0 && (*s == ' ' || *s == '\t')) { ++s; --len; }

        if (len > 0 && s[0] == '[') {
            /* Only inspect top-level keys before the first [section]. */
            break;
        }
        if (len > 0 && s[0] != '#') {
            const char *eq = memchr(s, '=', len);
            if (eq) {
                size_t klen = (size_t)(eq - s);
                while (klen > 0 && (s[klen - 1] == ' ' || s[klen - 1] == '\t')) --klen;
                char val_line[256];
                size_t vlen = len - (size_t)((eq + 1) - s);
                if (vlen >= sizeof val_line) vlen = sizeof val_line - 1;
                memcpy(val_line, eq + 1, vlen);
                val_line[vlen] = '\0';

                if (klen == 5 && memcmp(s, "model", 5) == 0 && model_out && model_cap > 0) {
                    parse_toml_string_val(val_line, model_out, model_cap);
                } else if (klen == 22 && memcmp(s, "model_reasoning_effort", 22) == 0 &&
                           effort_out && effort_cap > 0) {
                    parse_toml_string_val(val_line, effort_out, effort_cap);
                } else if (klen == 12 && memcmp(s, "service_tier", 12) == 0 && fast_out) {
                    char tier[32] = "";
                    parse_toml_string_val(val_line, tier, sizeof tier);
                    *fast_out = (strcmp(tier, "fast") == 0 || strcmp(tier, "priority") == 0);
                }
            }
        }

        if (!nl) break;
        p = nl + 1;
    }
}

void mcode_agent_parse_claude_settings_json(const char *json, size_t len,
                                            char *model_out, size_t model_cap,
                                            char *effort_out, size_t effort_cap) {
    if (model_out && model_cap > 0) model_out[0] = '\0';
    if (effort_out && effort_cap > 0) effort_out[0] = '\0';
    if (!json || len == 0) return;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (yyjson_is_obj(root)) {
        const char *m = jstr(root, "model");
        const char *e = jstr(root, "effortLevel");
        if (m && m[0] && model_out && model_cap > 0) snprintf(model_out, model_cap, "%s", m);
        if (e && e[0] && effort_out && effort_cap > 0) snprintf(effort_out, effort_cap, "%s", e);
    }
    yyjson_doc_free(doc);
}

static char *read_home_file(const char *rel_path, size_t *out_len) {
    if (out_len) *out_len = 0;
    const char *home = mcode_home_dir();
    if (!home || !home[0] || !rel_path || !rel_path[0]) return NULL;
    char path[MCODE_PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/%s", home, rel_path);
    if (n <= 0 || (size_t)n >= sizeof path) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0 || sz > 8 * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';
    if (out_len) *out_len = got;
    return buf;
}

static void load_cli_config_defaults(mcode_model_catalog *cat) {
    if (!cat) return;
    size_t len = 0;
    char *toml = read_home_file(".codex/config.toml", &len);
    if (toml) {
        mcode_agent_parse_codex_config_toml(toml,
            cat->cli_default_model[APP_AGENT_CODEX], sizeof cat->cli_default_model[APP_AGENT_CODEX],
            cat->cli_default_effort[APP_AGENT_CODEX], sizeof cat->cli_default_effort[APP_AGENT_CODEX],
            &cat->cli_default_fast[APP_AGENT_CODEX]);
        free(toml);
    }
    char *claude_json = read_home_file(".claude/settings.json", &len);
    if (claude_json) {
        mcode_agent_parse_claude_settings_json(claude_json, len,
            cat->cli_default_model[APP_AGENT_CLAUDE], sizeof cat->cli_default_model[APP_AGENT_CLAUDE],
            cat->cli_default_effort[APP_AGENT_CLAUDE], sizeof cat->cli_default_effort[APP_AGENT_CLAUDE]);
        free(claude_json);
    }
}

static bool load_codex_models_from_cache(mcode_model_catalog *cat) {
    size_t got = 0;
    char *buf = read_home_file(".codex/models_cache.json", &got);
    if (!buf) return false;

    mcode_model_option parsed[MCODE_MAX_MODELS_PER_AGENT];
    int cnt = mcode_agent_parse_codex_models_json(buf, got, parsed, MCODE_MAX_MODELS_PER_AGENT);
    free(buf);
    if (cnt <= 0) return false;
    memcpy(cat->items[APP_AGENT_CODEX], parsed, (size_t)cnt * sizeof parsed[0]);
    cat->count[APP_AGENT_CODEX] = cnt;
    cat->loaded_codex = true;
    return true;
}

int mcode_agent_parse_claude_models_json(const char *json, size_t len,
                                         mcode_model_option *out, int max_out,
                                         char *default_model_out, size_t default_model_cap) {
    if (default_model_out && default_model_cap > 0) default_model_out[0] = '\0';
    if (!json || len == 0 || !out || max_out <= 0) return 0;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return 0;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *arr = yyjson_is_arr(root) ? root : NULL;
    if (!arr && yyjson_is_obj(root)) {
        arr = yyjson_obj_get(root, "models");
        if (!yyjson_is_arr(arr)) {
            yyjson_val *resp = yyjson_obj_get(root, "response");
            if (yyjson_is_obj(resp)) {
                arr = yyjson_obj_get(resp, "models");
                if (!yyjson_is_arr(arr)) {
                    yyjson_val *inner = yyjson_obj_get(resp, "response");
                    if (yyjson_is_obj(inner)) arr = yyjson_obj_get(inner, "models");
                }
            }
        }
    }
    if (!yyjson_is_arr(arr)) {
        yyjson_doc_free(doc);
        return 0;
    }

    char resolved_ids[MCODE_MAX_MODELS_PER_AGENT][APP_MODEL_NAME_MAX];
    char default_resolved[APP_MODEL_NAME_MAX] = "";
    int count = 0;
    size_t idx, max;
    yyjson_val *m;
    yyjson_arr_foreach(arr, idx, max, m) {
        if (!yyjson_is_obj(m)) continue;
        const char *val = jstr(m, "value");
        const char *resolved = jstr(m, "resolvedModel");
        const char *disp = jstr(m, "displayName");
        const char *desc = jstr(m, "description");
        if (!val || !val[0]) continue;
        if (strcmp(val, "default") == 0) {
            if (resolved && resolved[0]) {
                snprintf(default_resolved, sizeof default_resolved, "%s", resolved);
            }
            continue;
        }
        if (count >= max_out) continue;

        bool dup = false;
        for (int i = 0; i < count; ++i) {
            if (strcmp(out[i].id, val) == 0) { dup = true; break; }
        }
        if (dup) continue;

        char label[96];
        if (disp && disp[0]) {
            if (ag_starts_with_icase(disp, "claude")) {
                snprintf(label, sizeof label, "%s", disp);
            } else {
                snprintf(label, sizeof label, "Claude %s", disp);
            }
        } else {
            snprintf(label, sizeof label, "%s", val);
        }
        const char *detail = (desc && desc[0]) ? desc : (resolved ? resolved : "");

        mcode_model_option *opt = &out[count];
        set_model_opt(opt, val, label, detail);

        int64_t cw = ji64(m, "contextWindow");
        if (cw <= 0) cw = ji64(m, "context_window");
        if (cw <= 0) cw = ji64(m, "maxContextWindow");
        if (cw <= 0) {
            bool is_1m = (strstr(val, "1m") != NULL || strstr(val, "1M") != NULL ||
                          (detail && (strstr(detail, "1M") != NULL || strstr(detail, "1m ") != NULL)));
            cw = is_1m ? 1000000 : 200000;
        }
        opt->context_window = cw;

        yyjson_val *sup_eff = yyjson_obj_get(m, "supportsEffort");
        bool allow_eff = !(yyjson_is_bool(sup_eff) && !yyjson_get_bool(sup_eff));
        yyjson_val *effs = allow_eff ? yyjson_obj_get(m, "supportedEffortLevels") : NULL;
        if (yyjson_is_arr(effs)) {
            size_t ei, emax;
            yyjson_val *ev;
            yyjson_arr_foreach(effs, ei, emax, ev) {
                if (opt->effort_count >= MCODE_MAX_EFFORTS_PER_MODEL) break;
                const char *es = yyjson_get_str(ev);
                if (!es || !es[0]) continue;
                snprintf(opt->efforts[opt->effort_count++], sizeof opt->efforts[0], "%s", es);
            }
        }
        if (count < MCODE_MAX_MODELS_PER_AGENT) {
            snprintf(resolved_ids[count], sizeof resolved_ids[count], "%s", resolved ? resolved : "");
        }
        ++count;
    }

    if (default_model_out && default_model_cap > 0 && default_resolved[0]) {
        const char *matched = default_resolved;
        for (int i = 0; i < count && i < MCODE_MAX_MODELS_PER_AGENT; ++i) {
            if (resolved_ids[i][0] && strcmp(resolved_ids[i], default_resolved) == 0) {
                matched = out[i].id;
                break;
            }
        }
        snprintf(default_model_out, default_model_cap, "%s", matched);
    }

    yyjson_doc_free(doc);
    return count;
}

static void on_agy_models_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    if (is_stderr) return;
    mcode_model_fetch *fetch = (mcode_model_fetch *)user;
    mcode_mutex_lock(&fetch->mu);
    if (fetch->stdout_buf.len < 256 * 1024) {
        mcode_str_append(&fetch->stdout_buf, data, len);
    }
    mcode_mutex_unlock(&fetch->mu);
}

static void on_agy_models_exit(int exit_code, bool killed, void *user) {
    (void)killed;
    mcode_model_fetch *fetch = (mcode_model_fetch *)user;
    mcode_mutex_lock(&fetch->mu);
    fetch->exit_code = exit_code;
    fetch->finished = true;
    mcode_mutex_unlock(&fetch->mu);
}

static void agy_fetch_destroy(mcode_model_fetch *fetch) {
    if (!fetch) return;
    if (fetch->proc) {
        mcode_proc_destroy(fetch->proc);
        fetch->proc = NULL;
    }
    mcode_str_free(&fetch->stdout_buf);
    mcode_str_free(&fetch->out_line);
    mcode_mutex_destroy(&fetch->mu);
    free(fetch);
}

static void claude_models_handle_line(mcode_model_fetch *fetch, const char *line) {
    if (!fetch || !line) return;
    while (*line && isspace((unsigned char)*line)) ++line;
    if (*line != '{') return;
    yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    bool should_stop = false;
    if (yyjson_is_obj(root)) {
        const char *type = jstr(root, "type");
        if (type && strcmp(type, "control_response") == 0) {
            yyjson_val *resp = yyjson_obj_get(root, "response");
            const char *rid = yyjson_is_obj(resp) ? jstr(resp, "request_id") : NULL;
            if (!rid || strcmp(rid, "mcode_models") == 0) {
                const char *sub = yyjson_is_obj(resp) ? jstr(resp, "subtype") : NULL;
                if (!sub || strcmp(sub, "error") != 0) {
                    mcode_model_option parsed[MCODE_MAX_MODELS_PER_AGENT];
                    char def_m[APP_MODEL_NAME_MAX] = "";
                    int cnt = mcode_agent_parse_claude_models_json(
                        line, strlen(line), parsed, MCODE_MAX_MODELS_PER_AGENT,
                        def_m, sizeof def_m);
                    if (cnt > 0) {
                        mcode_mutex_lock(&fetch->mu);
                        memcpy(fetch->parsed, parsed, (size_t)cnt * sizeof parsed[0]);
                        fetch->parsed_count = cnt;
                        snprintf(fetch->parsed_default, sizeof fetch->parsed_default, "%s", def_m);
                        fetch->got_models = true;
                        mcode_mutex_unlock(&fetch->mu);
                    }
                }
                should_stop = true;
            }
        }
    }
    yyjson_doc_free(doc);
    if (should_stop && fetch->proc) {
        mcode_proc_close_stdin(fetch->proc);
        mcode_proc_stop(fetch->proc);
    }
}

static void on_claude_models_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    if (is_stderr) return;
    mcode_model_fetch *fetch = (mcode_model_fetch *)user;
    for (size_t i = 0; i < len; ++i) {
        char c = data[i];
        if (c == '\r') continue;
        if (c == '\n') {
            claude_models_handle_line(fetch, mcode_str_cstr(&fetch->out_line));
            mcode_str_clear(&fetch->out_line);
        } else if (fetch->out_line.len < 2 * 1024 * 1024) {
            mcode_str_append(&fetch->out_line, &c, 1);
        }
    }
}

static void on_claude_models_exit(int exit_code, bool killed, void *user) {
    (void)killed;
    mcode_model_fetch *fetch = (mcode_model_fetch *)user;
    if (fetch->out_line.len > 0) {
        claude_models_handle_line(fetch, mcode_str_cstr(&fetch->out_line));
        mcode_str_clear(&fetch->out_line);
    }
    mcode_mutex_lock(&fetch->mu);
    fetch->exit_code = exit_code;
    fetch->finished = true;
    mcode_mutex_unlock(&fetch->mu);
}

void mcode_model_catalog_init(mcode_model_catalog *cat) {
    if (!cat) return;
    memset(cat, 0, sizeof *cat);
    load_claude_default_models(cat);
    if (!load_codex_models_from_cache(cat)) {
        load_codex_fallback_models(cat);
    }
    load_agy_fallback_models(cat);
    load_cli_config_defaults(cat);
}

/* Stagger back-to-back Antigravity CLI launches by 1s so parallel runs do not
 * race on agy startup/database initialization while never blocking the UI. */
static const double k_agy_launch_stagger_s = 1.0;
static double g_agy_next_launch_mono = 0.0;

double mcode_agent_reserve_agy_launch_slot(double *next_slot, double now, double min_gap_s) {
    if (!next_slot) return now;
    double launch_at = (now >= *next_slot) ? now : *next_slot;
    *next_slot = launch_at + (min_gap_s > 0.0 ? min_gap_s : 0.0);
    return launch_at;
}

static double agy_reserve_launch_slot(double now) {
    return mcode_agent_reserve_agy_launch_slot(&g_agy_next_launch_mono, now, k_agy_launch_stagger_s);
}

static void agy_note_immediate_launch(double now) {
    double next = now + k_agy_launch_stagger_s;
    if (next > g_agy_next_launch_mono) g_agy_next_launch_mono = next;
}

void mcode_model_catalog_refresh(mcode_model_catalog *cat, const mcode_cli_status *clis) {
    if (!cat) return;
    load_cli_config_defaults(cat);
    if (!load_codex_models_from_cache(cat) && cat->count[APP_AGENT_CODEX] == 0) {
        load_codex_fallback_models(cat);
    }
    if (clis && clis->available[APP_AGENT_CLAUDE] && clis->resolved_path[APP_AGENT_CLAUDE][0] &&
        !cat->claude_fetch) {
        mcode_model_fetch *fetch = calloc(1, sizeof *fetch);
        if (fetch) {
            mcode_mutex_init(&fetch->mu);
            mcode_str_init(&fetch->stdout_buf);
            mcode_str_init(&fetch->out_line);
            fetch->started_mono = mcode_now_mono();
            const char *argv[] = {
                clis->resolved_path[APP_AGENT_CLAUDE], "-p",
                "--input-format", "stream-json",
                "--output-format", "stream-json",
                "--verbose",
                "--no-session-persistence",
                "--disable-slash-commands",
                "--tools", "",
                NULL
            };
            fetch->proc = mcode_proc_spawn(&(mcode_proc_desc){
                .argv = argv,
                .cwd = NULL,
                .merge_stderr = false,
                .open_stdin = true,
                .on_bytes = on_claude_models_bytes,
                .on_exit = on_claude_models_exit,
                .user = fetch,
            });
            if (!fetch->proc) {
                agy_fetch_destroy(fetch);
            } else {
                static const char k_init[] =
                    "{\"type\":\"control_request\",\"request_id\":\"mcode_models\","
                    "\"request\":{\"subtype\":\"initialize\"}}\n";
                mcode_proc_write(fetch->proc, k_init, sizeof k_init - 1);
                cat->claude_fetch = fetch;
                cat->loading_claude = true;
            }
        }
    }
    if (clis && clis->available[APP_AGENT_AGY] && clis->resolved_path[APP_AGENT_AGY][0] &&
        !cat->agy_fetch) {
        mcode_model_fetch *fetch = calloc(1, sizeof *fetch);
        if (!fetch) return;
        mcode_mutex_init(&fetch->mu);
        mcode_str_init(&fetch->stdout_buf);
        mcode_str_init(&fetch->out_line);
        fetch->started_mono = mcode_now_mono();
        const char *argv[] = { clis->resolved_path[APP_AGENT_AGY], "models", NULL };
        fetch->proc = mcode_proc_spawn(&(mcode_proc_desc){
            .argv = argv,
            .cwd = NULL,
            .merge_stderr = false,
            .on_bytes = on_agy_models_bytes,
            .on_exit = on_agy_models_exit,
            .user = fetch,
        });
        if (!fetch->proc) {
            agy_fetch_destroy(fetch);
            return;
        }
        agy_note_immediate_launch(mcode_now_mono());
        cat->agy_fetch = fetch;
        cat->loading_agy = true;
    }
}

bool mcode_model_catalog_poll(mcode_model_catalog *cat) {
    if (!cat) return false;
    bool updated = false;

    if (cat->agy_fetch) {
        mcode_model_fetch *fetch = cat->agy_fetch;
        mcode_mutex_lock(&fetch->mu);
        bool finished = fetch->finished;
        mcode_mutex_unlock(&fetch->mu);
        if (finished) {
            if (fetch->exit_code == 0 && fetch->stdout_buf.len > 0) {
                mcode_model_option parsed[MCODE_MAX_MODELS_PER_AGENT];
                int cnt = mcode_agent_parse_agy_models_text(mcode_str_cstr(&fetch->stdout_buf),
                                                            parsed, MCODE_MAX_MODELS_PER_AGENT);
                if (cnt > 0) {
                    memcpy(cat->items[APP_AGENT_AGY], parsed, (size_t)cnt * sizeof parsed[0]);
                    cat->count[APP_AGENT_AGY] = cnt;
                    cat->loaded_agy = true;
                    updated = true;
                }
            }
            agy_fetch_destroy(fetch);
            cat->agy_fetch = NULL;
            cat->loading_agy = false;
        }
    }

    if (cat->claude_fetch) {
        mcode_model_fetch *fetch = cat->claude_fetch;
        mcode_mutex_lock(&fetch->mu);
        bool finished = fetch->finished;
        bool got_models = fetch->got_models;
        int cnt = fetch->parsed_count;
        mcode_mutex_unlock(&fetch->mu);
        if (!finished) {
            if (!fetch->timed_out && (mcode_now_mono() - fetch->started_mono) > 10.0) {
                fetch->timed_out = true;
                if (fetch->proc) {
                    mcode_proc_close_stdin(fetch->proc);
                    mcode_proc_stop(fetch->proc);
                }
            }
        } else {
            if (got_models && cnt > 0) {
                memcpy(cat->items[APP_AGENT_CLAUDE], fetch->parsed,
                       (size_t)cnt * sizeof fetch->parsed[0]);
                cat->count[APP_AGENT_CLAUDE] = cnt;
                if (!cat->cli_default_model[APP_AGENT_CLAUDE][0] && fetch->parsed_default[0]) {
                    snprintf(cat->cli_default_model[APP_AGENT_CLAUDE],
                             sizeof cat->cli_default_model[APP_AGENT_CLAUDE],
                             "%s", fetch->parsed_default);
                }
                cat->loaded_claude = true;
                updated = true;
            }
            agy_fetch_destroy(fetch);
            cat->claude_fetch = NULL;
            cat->loading_claude = false;
        }
    }

    return updated;
}

void mcode_model_catalog_begin_shutdown(mcode_model_catalog *cat) {
    if (!cat) return;
    if (cat->agy_fetch && cat->agy_fetch->proc) {
        mcode_proc_kill(cat->agy_fetch->proc);
    }
    if (cat->claude_fetch && cat->claude_fetch->proc) {
        mcode_proc_kill(cat->claude_fetch->proc);
    }
}

void mcode_model_catalog_free(mcode_model_catalog *cat) {
    if (!cat) return;
    if (cat->agy_fetch) {
        agy_fetch_destroy(cat->agy_fetch);
        cat->agy_fetch = NULL;
    }
    cat->loading_agy = false;
    if (cat->claude_fetch) {
        agy_fetch_destroy(cat->claude_fetch);
        cat->claude_fetch = NULL;
    }
    cat->loading_claude = false;
}

const char *mcode_agent_default_model(const app_settings *settings, app_agent_kind agent) {
    if (!settings) return "";
    switch (agent) {
    case APP_AGENT_CLAUDE: return settings->mcode.default_claude_model;
    case APP_AGENT_CODEX:  return settings->mcode.default_codex_model;
    case APP_AGENT_AGY:    return settings->mcode.default_agy_model;
    default:               return "";
    }
}

const char *mcode_agent_default_effort(const app_settings *settings, app_agent_kind agent) {
    if (!settings) return "";
    switch (agent) {
    case APP_AGENT_CLAUDE: return settings->mcode.default_claude_effort;
    case APP_AGENT_CODEX:  return settings->mcode.default_codex_effort;
    default:               return "";
    }
}

const char *mcode_agent_effective_model(const mcode_thread *thread, const app_settings *settings) {
    if (!thread) return "";
    if (thread->model[0]) return thread->model;
    return mcode_agent_default_model(settings, thread->agent);
}

const mcode_model_option *mcode_model_find(const mcode_model_catalog *cat, app_agent_kind agent,
                                           const char *model_id) {
    if (!cat || !model_id || !model_id[0] || agent < 0 || agent >= APP_AGENT_COUNT) return NULL;
    for (int i = 0; i < cat->count[agent]; ++i) {
        if (strcmp(cat->items[agent][i].id, model_id) == 0) {
            return &cat->items[agent][i];
        }
    }
    return NULL;
}

const char *mcode_model_display_label(const mcode_model_catalog *cat, app_agent_kind agent,
                                      const char *model_id) {
    if (!model_id || !model_id[0]) return "Auto";
    const mcode_model_option *opt = mcode_model_find(cat, agent, model_id);
    if (opt && opt->label[0]) return opt->label;
    return model_id;
}

const char *mcode_effort_display_label(const char *effort) {
    if (!effort || !effort[0]) return "";
    if (strcmp(effort, "minimal") == 0 || strcmp(effort, "Minimal") == 0) return "Minimal";
    if (strcmp(effort, "low") == 0 || strcmp(effort, "Low") == 0) return "Low";
    if (strcmp(effort, "medium") == 0 || strcmp(effort, "Medium") == 0) return "Medium";
    if (strcmp(effort, "high") == 0 || strcmp(effort, "High") == 0) return "High";
    if (strcmp(effort, "xhigh") == 0 || strcmp(effort, "XHigh") == 0) return "XHigh";
    if (strcmp(effort, "max") == 0 || strcmp(effort, "Max") == 0) return "Max";
    if (strcmp(effort, "ultra") == 0 || strcmp(effort, "Ultra") == 0) return "Ultra";
    return effort;
}

static void prettify_model_display_name(const char *src, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!src || !src[0]) return;
    size_t w = 0;
    for (size_t i = 0; src[i] && w + 1 < cap; ++i) {
        char ch = src[i];
        if (ch == '-' && i > 0 && isdigit((unsigned char)src[i - 1]) &&
            isupper((unsigned char)src[i + 1])) {
            ch = ' ';
        }
        out[w++] = ch;
    }
    out[w] = '\0';
}

void mcode_model_format_display(const mcode_model_catalog *cat, const mcode_thread *thread,
                                const app_settings *settings,
                                char *name_out, size_t name_cap,
                                char *effort_out, size_t effort_cap) {
    if (name_out && name_cap > 0) name_out[0] = '\0';
    if (effort_out && effort_cap > 0) effort_out[0] = '\0';
    if (!thread) return;

    app_agent_kind ag = thread->agent;
    const char *model_id = mcode_agent_effective_model(thread, settings);
    if (!model_id[0] && cat && ag >= 0 && ag < APP_AGENT_COUNT) {
        model_id = cat->cli_default_model[ag];
    }

    const mcode_model_option *opt = mcode_model_find(cat, ag, model_id);
    const char *raw_label = (opt && opt->label[0]) ? opt->label : model_id;

    char base_buf[128] = "";
    char paren_tag[32] = "";
    if (raw_label && raw_label[0]) {
        size_t len = strlen(raw_label);
        if (len >= 4 && raw_label[len - 1] == ')') {
            const char *lp = strrchr(raw_label, '(');
            if (lp && lp > raw_label && lp[-1] == ' ') {
                size_t tag_len = (size_t)((raw_label + len - 1) - (lp + 1));
                size_t base_len = (size_t)((lp - 1) - raw_label);
                if (tag_len > 0 && tag_len < sizeof paren_tag && base_len > 0) {
                    memcpy(paren_tag, lp + 1, tag_len);
                    paren_tag[tag_len] = '\0';
                    if (base_len >= sizeof base_buf) base_len = sizeof base_buf - 1;
                    memcpy(base_buf, raw_label, base_len);
                    base_buf[base_len] = '\0';
                }
            }
        }
        if (!base_buf[0]) {
            snprintf(base_buf, sizeof base_buf, "%s", raw_label);
        }
    }

    if (name_out && name_cap > 0) {
        if (base_buf[0]) {
            prettify_model_display_name(base_buf, name_out, name_cap);
        } else {
            snprintf(name_out, name_cap, "Auto");
        }
    }

    if (effort_out && effort_cap > 0) {
        const char *eff = "";
        if (thread->reasoning_effort[0]) {
            eff = mcode_effort_display_label(thread->reasoning_effort);
        } else if (paren_tag[0]) {
            eff = mcode_effort_display_label(paren_tag);
        } else if (cat && ag >= 0 && ag < APP_AGENT_COUNT && cat->cli_default_effort[ag][0]) {
            eff = mcode_effort_display_label(cat->cli_default_effort[ag]);
        } else if (opt && opt->default_effort[0]) {
            eff = mcode_effort_display_label(opt->default_effort);
        }
        snprintf(effort_out, effort_cap, "%s", eff);
    }
}

bool mcode_model_supports_fast(const mcode_model_catalog *cat, const mcode_thread *thread,
                               const app_settings *settings, const char **out_desc) {
    if (out_desc) *out_desc = "";
    if (!cat || !thread) return false;
    app_agent_kind ag = thread->agent;
    if (ag < 0 || ag >= APP_AGENT_COUNT) return false;
    const char *model_id = mcode_agent_effective_model(thread, settings);
    if (!model_id[0]) model_id = cat->cli_default_model[ag];
    const mcode_model_option *opt = mcode_model_find(cat, ag, model_id);
    if (!opt || !opt->supports_fast) return false;
    if (out_desc) *out_desc = opt->fast_desc;
    return true;
}

bool mcode_thread_is_fast_mode(const mcode_model_catalog *cat, const mcode_thread *thread) {
    if (!thread) return false;
    if (thread->speed_mode == MCODE_SPEED_FAST) return true;
    if (thread->speed_mode == MCODE_SPEED_STANDARD) return false;
    if (cat && thread->agent >= 0 && thread->agent < APP_AGENT_COUNT) {
        return cat->cli_default_fast[thread->agent];
    }
    return false;
}

int64_t mcode_model_context_window(const mcode_model_catalog *cat, const mcode_thread *thread,
                                   const app_settings *settings) {
    if (!thread) return 0;
    app_agent_kind ag = thread->agent;
    if (ag < 0 || ag >= APP_AGENT_COUNT) return 0;
    const char *model_id = mcode_agent_effective_model(thread, settings);
    if (!model_id[0] && cat) model_id = cat->cli_default_model[ag];
    const mcode_model_option *opt = mcode_model_find(cat, ag, model_id);
    if (opt && opt->context_window > 0) return opt->context_window;
    if (ag == APP_AGENT_CLAUDE) return 200000;
    if (ag == APP_AGENT_CODEX) return 272000;
    if (ag == APP_AGENT_AGY) {
        if (model_id && strstr(model_id, "claude") != NULL) return 200000;
        return 1000000;
    }
    return 0;
}

/* ---- Live Provider Usage & Quota Tracker ---- */

static bool reset_credit_is_available(const mcode_reset_credit *c) {
    if (!c) return false;
    return !c->status[0] || strcmp(c->status, "available") == 0;
}

static bool reset_credit_comes_before(const mcode_reset_credit *a, const mcode_reset_credit *b) {
    bool a_avail = reset_credit_is_available(a);
    bool b_avail = reset_credit_is_available(b);
    if (a_avail != b_avail) return a_avail;
    bool a_exp = a->expires_at > 0;
    bool b_exp = b->expires_at > 0;
    if (a_exp != b_exp) return a_exp;
    if (a_exp && a->expires_at != b->expires_at) return a->expires_at < b->expires_at;
    if (a->granted_at != b->granted_at) return a->granted_at < b->granted_at;
    return strcmp(a->id, b->id) < 0;
}

static bool parse_codex_reset_credits_val(yyjson_val *res_obj, mcode_provider_quota *out) {
    if (!yyjson_is_obj(res_obj) || !out) return false;
    yyjson_val *rc = yyjson_obj_get(res_obj, "rateLimitResetCredits");
    if (!rc) return false;

    out->reset_credits_checked = true;
    out->reset_credits_available = 0;
    out->reset_credit_count = 0;
    if (yyjson_is_null(rc) || !yyjson_is_obj(rc)) return true;

    yyjson_val *avail_v = yyjson_obj_get(rc, "availableCount");
    bool has_avail_count = yyjson_is_num(avail_v);
    if (has_avail_count) {
        int64_t avail = ji64(rc, "availableCount");
        out->reset_credits_available = avail > 0 ? avail : 0;
    }

    yyjson_val *arr = yyjson_obj_get(rc, "credits");
    int avail_seen = 0;
    if (yyjson_is_arr(arr)) {
        size_t idx, max;
        yyjson_val *cv;
        yyjson_arr_foreach(arr, idx, max, cv) {
            if (!yyjson_is_obj(cv)) continue;
            const char *cid = jstr(cv, "id");
            if (!cid || !cid[0]) continue;

            mcode_reset_credit item;
            memset(&item, 0, sizeof item);
            snprintf(item.id, sizeof item.id, "%s", cid);
            const char *rtype = jstr(cv, "resetType");
            if (rtype && rtype[0]) snprintf(item.reset_type, sizeof item.reset_type, "%s", rtype);
            const char *st = jstr(cv, "status");
            if (st && st[0]) snprintf(item.status, sizeof item.status, "%s", st);
            item.granted_at = ji64(cv, "grantedAt");
            item.expires_at = ji64(cv, "expiresAt");
            const char *title = jstr(cv, "title");
            if (title && title[0]) snprintf(item.title, sizeof item.title, "%s", title);
            const char *desc = jstr(cv, "description");
            if (desc && desc[0]) snprintf(item.description, sizeof item.description, "%s", desc);

            if (reset_credit_is_available(&item)) ++avail_seen;

            if (out->reset_credit_count < MCODE_MAX_RESET_CREDITS) {
                out->reset_credits[out->reset_credit_count++] = item;
            } else {
                /* Keep the highest-priority (available, soonest-expiring) entries if list exceeds cap. */
                int worst = 0;
                for (int i = 1; i < out->reset_credit_count; ++i) {
                    if (reset_credit_comes_before(&out->reset_credits[worst], &out->reset_credits[i])) {
                        worst = i;
                    }
                }
                if (reset_credit_comes_before(&item, &out->reset_credits[worst])) {
                    out->reset_credits[worst] = item;
                }
            }
        }
    }

    for (int i = 1; i < out->reset_credit_count; ++i) {
        mcode_reset_credit key = out->reset_credits[i];
        int j = i - 1;
        while (j >= 0 && reset_credit_comes_before(&key, &out->reset_credits[j])) {
            out->reset_credits[j + 1] = out->reset_credits[j];
            --j;
        }
        out->reset_credits[j + 1] = key;
    }

    if (!has_avail_count) {
        out->reset_credits_available = avail_seen;
    }
    return true;
}

static bool parse_codex_rate_limits_result(yyjson_val *src, mcode_provider_quota *out) {
    if (!yyjson_is_obj(src) || !out) return false;
    bool got_rc = parse_codex_reset_credits_val(src, out);
    yyjson_val *rl = yyjson_obj_get(src, "rateLimits");
    if (!yyjson_is_obj(rl)) {
        yyjson_val *by_id = yyjson_obj_get(src, "rateLimitsByLimitId");
        if (yyjson_is_obj(by_id)) {
            yyjson_val *codex_rl = yyjson_obj_get(by_id, "codex");
            if (yyjson_is_obj(codex_rl)) {
                rl = codex_rl;
            } else {
                size_t idx, max;
                yyjson_val *k, *v;
                yyjson_obj_foreach(by_id, idx, max, k, v) {
                    (void)k;
                    if (yyjson_is_obj(v)) { rl = v; break; }
                }
            }
        }
    }
    if (!yyjson_is_obj(rl)) rl = src;
    bool got_rl = parse_codex_rate_snapshot(rl, out);
    return got_rl || got_rc;
}

bool mcode_agent_parse_codex_rate_limits_json(const char *json, size_t len,
                                              mcode_provider_quota *out) {
    if (!json || len == 0 || !out) return false;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *src = root;
    if (yyjson_is_obj(root)) {
        yyjson_val *res = yyjson_obj_get(root, "result");
        if (yyjson_is_obj(res)) src = res;
    }
    bool ok = parse_codex_rate_limits_result(src, out);
    yyjson_doc_free(doc);
    return ok;
}

static mcode_reset_credit_outcome parse_codex_reset_consume_result_val(yyjson_val *res_v,
                                                                       char *err_out,
                                                                       size_t err_cap) {
    if (err_out && err_cap) err_out[0] = '\0';
    if (!yyjson_is_obj(res_v)) {
        if (err_out && err_cap) {
            snprintf(err_out, err_cap, "Unexpected reset credit response from Codex.");
        }
        return MCODE_RESET_OUTCOME_ERROR;
    }
    const char *outcome = jstr(res_v, "outcome");
    if (!outcome || !outcome[0]) {
        if (err_out && err_cap) {
            snprintf(err_out, err_cap, "Codex response did not include a reset outcome.");
        }
        return MCODE_RESET_OUTCOME_ERROR;
    }
    if (strcmp(outcome, "reset") == 0) return MCODE_RESET_OUTCOME_RESET;
    if (strcmp(outcome, "nothingToReset") == 0) return MCODE_RESET_OUTCOME_NOTHING_TO_RESET;
    if (strcmp(outcome, "noCredit") == 0) return MCODE_RESET_OUTCOME_NO_CREDIT;
    if (strcmp(outcome, "alreadyRedeemed") == 0) return MCODE_RESET_OUTCOME_ALREADY_REDEEMED;
    if (err_out && err_cap) {
        snprintf(err_out, err_cap, "Unknown reset outcome: %s", outcome);
    }
    return MCODE_RESET_OUTCOME_ERROR;
}

mcode_reset_credit_outcome mcode_agent_parse_codex_reset_consume_json(const char *json, size_t len,
                                                                      char *err_out, size_t err_cap) {
    if (err_out && err_cap) err_out[0] = '\0';
    if (!json || len == 0) return MCODE_RESET_OUTCOME_ERROR;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) {
        if (err_out && err_cap) snprintf(err_out, err_cap, "Invalid JSON from Codex.");
        return MCODE_RESET_OUTCOME_ERROR;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    mcode_reset_credit_outcome out = MCODE_RESET_OUTCOME_ERROR;
    if (yyjson_is_obj(root)) {
        yyjson_val *err_v = yyjson_obj_get(root, "error");
        if (yyjson_is_obj(err_v)) {
            const char *emsg = jstr(err_v, "message");
            if (err_out && err_cap) {
                snprintf(err_out, err_cap, "%s",
                         (emsg && emsg[0]) ? emsg : "Codex failed to redeem reset credit.");
            }
        } else {
            yyjson_val *res_v = yyjson_obj_get(root, "result");
            out = parse_codex_reset_consume_result_val(yyjson_is_obj(res_v) ? res_v : root,
                                                       err_out, err_cap);
        }
    } else if (err_out && err_cap) {
        snprintf(err_out, err_cap, "Unexpected reset credit response from Codex.");
    }
    yyjson_doc_free(doc);
    return out;
}

static bool parse_codex_account_usage_val(yyjson_val *src, const char *today_ymd,
                                          mcode_provider_quota *out) {
    if (!yyjson_is_obj(src) || !out) return false;
    bool got = false;
    yyjson_val *sum = yyjson_obj_get(src, "summary");
    if (yyjson_is_obj(sum)) {
        int64_t life = ji64(sum, "lifetimeTokens");
        int streak = (int)ji64(sum, "currentStreakDays");
        if (life > 0) {
            out->account_lifetime_tokens = life;
            got = true;
        }
        if (streak > 0) out->current_streak_days = streak;
    }
    yyjson_val *buckets = yyjson_obj_get(src, "dailyUsageBuckets");
    if (yyjson_is_arr(buckets) && today_ymd && today_ymd[0]) {
        size_t idx, max;
        yyjson_val *b;
        yyjson_arr_foreach(buckets, idx, max, b) {
            const char *sd = jstr(b, "startDate");
            if (sd && strncmp(sd, today_ymd, 10) == 0) {
                int64_t toks = ji64(b, "tokens");
                if (toks >= 0) {
                    out->account_today_tokens = toks;
                    got = true;
                }
                break;
            }
        }
    }
    return got;
}

struct mcode_usage_fetch {
    mcode_proc *proc;
    mcode_mutex mu;
    mcode_str out_line;
    char today_ymd[16];
    double started_mono;
    bool sent_queries;
    bool got_rate_limits;
    bool got_account_usage;
    bool timed_out;
    bool finished;
    mcode_provider_quota result;
};

static void usage_fetch_send_queries(mcode_usage_fetch *f) {
    if (!f || !f->proc) return;
    static const char k_queries[] =
        "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"account/rateLimits/read\","
        "\"params\":{\"excludeResetCreditDetails\":false}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"account/usage/read\",\"params\":{}}\n";
    mcode_proc_write(f->proc, k_queries, sizeof k_queries - 1);
}

static void usage_fetch_handle_line(mcode_usage_fetch *f, const char *line) {
    if (!f || !line) return;
    while (*line && isspace((unsigned char)*line)) ++line;
    if (*line != '{') return;

    yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return;
    }

    yyjson_val *id_v = yyjson_obj_get(root, "id");
    if (yyjson_is_int(id_v)) {
        int64_t rid = yyjson_get_sint(id_v);
        yyjson_val *err_v = yyjson_obj_get(root, "error");
        yyjson_val *res_v = yyjson_obj_get(root, "result");

        bool should_send = false;
        bool should_stop = false;

        mcode_mutex_lock(&f->mu);
        if (rid == 1) {
            if (err_v) {
                const char *emsg = jstr(err_v, "message");
                snprintf(f->result.error, sizeof f->result.error, "%s",
                         emsg ? emsg : "Codex initialize failed");
                should_stop = true;
            } else if (!f->sent_queries) {
                f->sent_queries = true;
                should_send = true;
            }
        } else if (rid == 2) {
            f->got_rate_limits = true;
            if (err_v) {
                const char *emsg = jstr(err_v, "message");
                if (emsg && emsg[0]) {
                    snprintf(f->result.error, sizeof f->result.error, "%s", emsg);
                }
            } else if (yyjson_is_obj(res_v)) {
                parse_codex_rate_limits_result(res_v, &f->result);
            }
            if (f->got_account_usage) should_stop = true;
        } else if (rid == 3) {
            f->got_account_usage = true;
            if (!err_v && yyjson_is_obj(res_v)) {
                parse_codex_account_usage_val(res_v, f->today_ymd, &f->result);
            }
            if (f->got_rate_limits) should_stop = true;
        }
        mcode_mutex_unlock(&f->mu);

        if (should_send) {
            usage_fetch_send_queries(f);
        } else if (should_stop && f->proc) {
            mcode_proc_close_stdin(f->proc);
            mcode_proc_stop(f->proc);
        }
    }

    yyjson_doc_free(doc);
}

static void on_usage_fetch_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    if (is_stderr) return;
    mcode_usage_fetch *f = (mcode_usage_fetch *)user;
    for (size_t i = 0; i < len; ++i) {
        if (data[i] == '\n') {
            usage_fetch_handle_line(f, mcode_str_cstr(&f->out_line));
            mcode_str_clear(&f->out_line);
        } else if (f->out_line.len < 256 * 1024) {
            mcode_str_append(&f->out_line, &data[i], 1);
        }
    }
}

static void on_usage_fetch_exit(int exit_code, bool killed, void *user) {
    (void)exit_code;
    (void)killed;
    mcode_usage_fetch *f = (mcode_usage_fetch *)user;
    if (f->out_line.len > 0) {
        usage_fetch_handle_line(f, mcode_str_cstr(&f->out_line));
        mcode_str_clear(&f->out_line);
    }
    mcode_mutex_lock(&f->mu);
    f->finished = true;
    mcode_mutex_unlock(&f->mu);
}

static void usage_fetch_destroy(mcode_usage_fetch *f) {
    if (!f) return;
    if (f->proc) {
        mcode_proc_destroy(f->proc);
        f->proc = NULL;
    }
    mcode_str_free(&f->out_line);
    mcode_mutex_destroy(&f->mu);
    free(f);
}

struct mcode_reset_consume {
    mcode_proc *proc;
    mcode_mutex mu;
    mcode_str out_line;
    char idempotency_key[40];
    char credit_id[128];
    double started_mono;
    bool sent_consume;
    bool got_consume;
    bool sent_refresh;
    bool got_refresh;
    bool timed_out;
    bool finished;
    mcode_reset_credit_outcome outcome;
    char error[160];
    mcode_provider_quota refreshed_quota;
};

static void reset_consume_send_consume(mcode_reset_consume *c) {
    if (!c || !c->proc) return;
    static const char k_initialized[] = "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\"}\n";
    mcode_proc_write(c->proc, k_initialized, sizeof k_initialized - 1);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", 2);
    yyjson_mut_obj_add_str(doc, root, "method", "account/rateLimitResetCredit/consume");
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, params, "idempotencyKey", c->idempotency_key);
    if (c->credit_id[0]) {
        yyjson_mut_obj_add_strcpy(doc, params, "creditId", c->credit_id);
    }
    yyjson_mut_obj_add_val(doc, root, "params", params);
    send_json_doc(c->proc, doc);
    yyjson_mut_doc_free(doc);
}

static void reset_consume_send_refresh(mcode_reset_consume *c) {
    if (!c || !c->proc) return;
    static const char k_refresh[] =
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"account/rateLimits/read\","
        "\"params\":{\"excludeResetCreditDetails\":false}}\n";
    mcode_proc_write(c->proc, k_refresh, sizeof k_refresh - 1);
}

static void reset_consume_handle_line(mcode_reset_consume *c, const char *line) {
    if (!c || !line) return;
    while (*line && isspace((unsigned char)*line)) ++line;
    if (*line != '{') return;

    yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return;
    }

    yyjson_val *id_v = yyjson_obj_get(root, "id");
    if (yyjson_is_int(id_v)) {
        int64_t rid = yyjson_get_sint(id_v);
        yyjson_val *err_v = yyjson_obj_get(root, "error");
        yyjson_val *res_v = yyjson_obj_get(root, "result");

        bool should_send_consume = false;
        bool should_send_refresh = false;
        bool should_stop = false;

        mcode_mutex_lock(&c->mu);
        if (rid == 1) {
            if (err_v) {
                const char *emsg = jstr(err_v, "message");
                snprintf(c->error, sizeof c->error, "%s",
                         (emsg && emsg[0]) ? emsg : "Codex initialize failed.");
                c->outcome = MCODE_RESET_OUTCOME_ERROR;
                should_stop = true;
            } else if (!c->sent_consume) {
                c->sent_consume = true;
                should_send_consume = true;
            }
        } else if (rid == 2) {
            c->got_consume = true;
            if (err_v) {
                const char *emsg = jstr(err_v, "message");
                snprintf(c->error, sizeof c->error, "%s",
                         (emsg && emsg[0]) ? emsg : "Codex failed to redeem reset credit.");
                c->outcome = MCODE_RESET_OUTCOME_ERROR;
                should_stop = true;
            } else {
                c->outcome = parse_codex_reset_consume_result_val(res_v, c->error, sizeof c->error);
                if (c->outcome != MCODE_RESET_OUTCOME_ERROR && !c->sent_refresh) {
                    c->sent_refresh = true;
                    should_send_refresh = true;
                } else {
                    should_stop = true;
                }
            }
        } else if (rid == 3) {
            if (!err_v && yyjson_is_obj(res_v)) {
                if (parse_codex_rate_limits_result(res_v, &c->refreshed_quota)) {
                    c->got_refresh = true;
                }
            }
            should_stop = true;
        }
        mcode_mutex_unlock(&c->mu);

        if (should_send_consume) {
            reset_consume_send_consume(c);
        } else if (should_send_refresh) {
            reset_consume_send_refresh(c);
        } else if (should_stop && c->proc) {
            mcode_proc_close_stdin(c->proc);
            mcode_proc_stop(c->proc);
        }
    }

    yyjson_doc_free(doc);
}

static void on_reset_consume_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    if (is_stderr) return;
    mcode_reset_consume *c = (mcode_reset_consume *)user;
    for (size_t i = 0; i < len; ++i) {
        if (data[i] == '\n') {
            reset_consume_handle_line(c, mcode_str_cstr(&c->out_line));
            mcode_str_clear(&c->out_line);
        } else if (c->out_line.len < 256 * 1024) {
            mcode_str_append(&c->out_line, &data[i], 1);
        }
    }
}

static void on_reset_consume_exit(int exit_code, bool killed, void *user) {
    (void)exit_code;
    (void)killed;
    mcode_reset_consume *c = (mcode_reset_consume *)user;
    if (c->out_line.len > 0) {
        reset_consume_handle_line(c, mcode_str_cstr(&c->out_line));
        mcode_str_clear(&c->out_line);
    }
    mcode_mutex_lock(&c->mu);
    c->finished = true;
    mcode_mutex_unlock(&c->mu);
}

static void reset_consume_destroy(mcode_reset_consume *c) {
    if (!c) return;
    if (c->proc) {
        mcode_proc_destroy(c->proc);
        c->proc = NULL;
    }
    mcode_str_free(&c->out_line);
    mcode_mutex_destroy(&c->mu);
    free(c);
}

static void format_local_today_ymd(char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    time_t now = time(NULL);
    struct tm lt;
#ifdef _WIN32
    if (localtime_s(&lt, &now) != 0) return;
#else
    if (!localtime_r(&now, &lt)) return;
#endif
    snprintf(out, cap, "%04d-%02d-%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
}

static int64_t days_from_civil_utc(int64_t y, unsigned m, unsigned d) {
    y -= (m <= 2) ? 1 : 0;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? (unsigned)-3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static int64_t parse_iso8601_utc_epoch(const char *s) {
    if (!s || strlen(s) < 19) return 0;
    int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
    if (sscanf(s, "%d-%d-%dT%d:%d:%d", &yr, &mo, &dy, &hr, &mn, &sc) != 6) return 0;
    if (yr <= 1970 || mo < 1 || mo > 12 || dy < 1 || dy > 31) return 0;
    if (hr < 0 || hr > 23 || mn < 0 || mn > 59 || sc < 0 || sc > 60) return 0;
    int64_t days = days_from_civil_utc(yr, (unsigned)mo, (unsigned)dy);
    return days * 86400LL + (int64_t)hr * 3600LL + (int64_t)mn * 60LL + (int64_t)sc;
}

bool mcode_agent_parse_agy_usage_json(const char *json, size_t len,
                                      mcode_provider_quota *out) {
    if (!json || len == 0 || !out) return false;
    /* Find the JSON object in stdout (skipping any leading ANSI/spinner chatter). */
    const char *start = memchr(json, '{', len);
    if (!start) return false;
    size_t rem_len = len - (size_t)(start - json);
    yyjson_doc *doc = yyjson_read(start, rem_len, YYJSON_READ_STOP_WHEN_DONE);
    if (!doc) return false;

    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *cmd = yyjson_is_obj(root) ? yyjson_obj_get(root, "command") : NULL;
    yyjson_val *data = yyjson_is_obj(cmd) ? yyjson_obj_get(cmd, "data") : NULL;
    yyjson_val *groups = yyjson_is_obj(data) ? yyjson_obj_get(data, "groups") : NULL;

    bool got_any = false;
    if (yyjson_is_arr(groups)) {
        out->group_count = 0;
        size_t gi, gmax;
        yyjson_val *gv;
        yyjson_arr_foreach(groups, gi, gmax, gv) {
            if (out->group_count >= MCODE_MAX_QUOTA_GROUPS || !yyjson_is_obj(gv)) break;
            const char *gname = jstr(gv, "name");
            yyjson_val *buckets = yyjson_obj_get(gv, "buckets");
            if (!yyjson_is_arr(buckets)) continue;

            mcode_quota_group grp;
            memset(&grp, 0, sizeof grp);
            snprintf(grp.name, sizeof grp.name, "%s", (gname && gname[0]) ? gname : "Models");

            size_t bi, bmax;
            yyjson_val *bv;
            yyjson_arr_foreach(buckets, bi, bmax, bv) {
                if (!yyjson_is_obj(bv)) continue;
                yyjson_val *rem_v = yyjson_obj_get(bv, "remaining_fraction");
                if (!yyjson_is_num(rem_v)) continue;
                double rem = yyjson_get_num(rem_v);
                if (rem < 0.0) rem = 0.0;
                if (rem > 1.0) rem = 1.0;
                /* Match `agy -p "/usage"` terminal display by flooring remaining_fraction * 100. */
                int rem_pct = clamp_percent((int)(rem * 100.0 + 1e-9));
                int used_pct = clamp_percent(100 - rem_pct);
                int64_t resets = parse_iso8601_utc_epoch(jstr(bv, "reset_time"));
                const char *win = jstr(bv, "window");
                const char *bid = jstr(bv, "id");
                const char *bname = jstr(bv, "name");

                bool is_weekly = (win && (strcmp(win, "weekly") == 0 || strcmp(win, "7d") == 0)) ||
                                 (bid && strstr(bid, "weekly") != NULL) ||
                                 (bname && strstr(bname, "Weekly") != NULL);
                mcode_rate_window *dst_w = is_weekly ? &grp.secondary : &grp.primary;
                dst_w->available = true;
                dst_w->used_percent = used_pct;
                dst_w->window_mins = is_weekly ? 10080 : 300;
                dst_w->resets_at = resets;
            }

            if (grp.primary.available || grp.secondary.available) {
                out->groups[out->group_count++] = grp;
                got_any = true;
            }
        }
    }

    if (got_any) {
        out->primary = out->groups[0].primary;
        out->secondary = out->groups[0].secondary;
        out->available = true;
        out->auth_checked = true;
        out->logged_in = true;
        out->updated_mono = mcode_now_mono();
        out->updated_epoch = mcode_now_epoch();
        out->error[0] = '\0';
    }
    yyjson_doc_free(doc);
    return got_any;
}

bool mcode_agent_parse_claude_auth_json(const char *json, size_t len,
                                        mcode_provider_quota *out) {
    if (!json || len == 0 || !out) return false;
    const char *start = memchr(json, '{', len);
    if (!start) return false;
    size_t rem_len = len - (size_t)(start - json);
    yyjson_doc *doc = yyjson_read(start, rem_len, YYJSON_READ_STOP_WHEN_DONE);
    if (!doc) return false;

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return false;
    }

    yyjson_val *li = yyjson_obj_get(root, "loggedIn");
    if (yyjson_is_bool(li)) {
        out->auth_checked = true;
        out->logged_in = yyjson_get_bool(li);
    }
    const char *method = jstr(root, "authMethod");
    if (method && method[0]) {
        snprintf(out->auth_method, sizeof out->auth_method, "%s", method);
    }
    const char *plan = jstr(root, "subscriptionType");
    if (!plan || !plan[0]) plan = jstr(root, "billingType");
    if (!plan || !plan[0]) plan = jstr(root, "plan");
    if (plan && plan[0]) {
        snprintf(out->plan, sizeof out->plan, "%s", plan);
    }
    out->updated_mono = mcode_now_mono();
    out->updated_epoch = mcode_now_epoch();
    yyjson_doc_free(doc);
    return out->auth_checked;
}

static bool parse_claude_usage_window(yyjson_val *w, int64_t default_mins,
                                      mcode_rate_window *out) {
    if (!yyjson_is_obj(w) || !out) return false;
    yyjson_val *uv = yyjson_obj_get(w, "utilization");
    if (!yyjson_is_num(uv)) uv = yyjson_obj_get(w, "percent");
    if (!yyjson_is_num(uv)) return false;
    double u = yyjson_get_num(uv);
    /* Claude get_usage reports 0..100 percentages; handle 0..1 ratios defensively too. */
    int pct = clamp_percent((int)((u > 0.0 && u < 1.0 ? u * 100.0 : u) + 0.5));
    int64_t resets = 0;
    yyjson_val *rv = yyjson_obj_get(w, "resets_at");
    if (!rv) rv = yyjson_obj_get(w, "resetsAt");
    if (yyjson_is_str(rv)) {
        resets = parse_iso8601_utc_epoch(yyjson_get_str(rv));
    } else if (yyjson_is_num(rv)) {
        double rnum = yyjson_get_num(rv);
        if (rnum > 1e12) rnum /= 1000.0;
        if (rnum > 0.0) resets = (int64_t)rnum;
    }
    out->available = true;
    out->used_percent = pct;
    out->window_mins = default_mins;
    out->resets_at = resets;
    return true;
}

bool mcode_agent_parse_claude_usage_json(const char *json, size_t len,
                                         mcode_provider_quota *out) {
    if (!json || len == 0 || !out) return false;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *body = root;
    if (yyjson_is_obj(root)) {
        const char *type = jstr(root, "type");
        if (type && strcmp(type, "control_response") == 0) {
            yyjson_val *resp = yyjson_obj_get(root, "response");
            const char *sub = yyjson_is_obj(resp) ? jstr(resp, "subtype") : NULL;
            if (sub && strcmp(sub, "error") == 0) {
                yyjson_doc_free(doc);
                return false;
            }
            body = yyjson_is_obj(resp) ? yyjson_obj_get(resp, "response") : NULL;
        } else if (!yyjson_obj_get(root, "rate_limits") &&
                   yyjson_is_obj(yyjson_obj_get(root, "response"))) {
            body = yyjson_obj_get(root, "response");
        }
    }
    if (!yyjson_is_obj(body)) {
        yyjson_doc_free(doc);
        return false;
    }

    const char *sub_type = jstr(body, "subscription_type");
    if (!sub_type || !sub_type[0]) sub_type = jstr(body, "subscriptionType");
    if (sub_type && sub_type[0]) {
        snprintf(out->plan, sizeof out->plan, "%s", sub_type);
    }

    bool got_any = false;
    yyjson_val *rl = yyjson_obj_get(body, "rate_limits");
    if (yyjson_is_obj(rl)) {
        yyjson_val *five = yyjson_obj_get(rl, "five_hour");
        if (!five) five = yyjson_obj_get(rl, "fiveHour");
        yyjson_val *seven = yyjson_obj_get(rl, "seven_day");
        if (!seven) seven = yyjson_obj_get(rl, "sevenDay");
        if (parse_claude_usage_window(five, 300, &out->primary)) got_any = true;
        if (parse_claude_usage_window(seven, 10080, &out->secondary)) got_any = true;
    }
    if (got_any) {
        out->available = true;
        out->auth_checked = true;
        out->logged_in = true;
        out->updated_mono = mcode_now_mono();
        out->updated_epoch = mcode_now_epoch();
        out->error[0] = '\0';
    }
    yyjson_doc_free(doc);
    return got_any;
}

static bool read_jsonl_line(FILE *f, char **buf_io, size_t *cap_io, size_t *out_len) {
    size_t len = 0;
    const size_t k_max_line = 4u * 1024u * 1024u;
    if (!*buf_io || *cap_io == 0) {
        *cap_io = 65536;
        *buf_io = malloc(*cap_io);
        if (!*buf_io) { *cap_io = 0; return false; }
    }
    for (;;) {
        if (!fgets(*buf_io + len, (int)(*cap_io - len), f)) {
            if (len == 0) return false;
            break;
        }
        len += strlen(*buf_io + len);
        if (len > 0 && (*buf_io)[len - 1] == '\n') break;
        if (len + 1 < *cap_io) break; /* EOF without trailing newline */
        if (*cap_io >= k_max_line) {
            /* Discard rest of oversized line cleanly so the next line parses intact. */
            int ch;
            while ((ch = fgetc(f)) != EOF && ch != '\n') {}
            *out_len = 0;
            (*buf_io)[0] = '\0';
            return true;
        }
        size_t ncap = (*cap_io) * 2;
        if (ncap > k_max_line) ncap = k_max_line;
        char *grown = realloc(*buf_io, ncap);
        if (!grown) return false;
        *buf_io = grown;
        *cap_io = ncap;
    }
    *out_len = len;
    return true;
}

static void scan_claude_jsonl_file(const char *path, const char *today_ymd,
                                   int64_t *today_tok, int64_t *life_tok, double *cost_usd,
                                   char **line_buf, size_t *line_cap) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    double max_session_cost = 0.0;
    size_t llen = 0;
    while (read_jsonl_line(f, line_buf, line_cap, &llen)) {
        if (llen == 0) continue;
        const char *line = *line_buf;
        bool has_usage = (strstr(line, "\"usage\"") != NULL);
        bool has_cost = (!has_usage && strstr(line, "\"cost-state\"") != NULL);
        if (!has_usage && !has_cost) continue;
        yyjson_doc *doc = yyjson_read(line, llen, 0);
        if (!doc) continue;
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (yyjson_is_obj(root)) {
            const char *type = jstr(root, "type");
            if (has_cost && type && strcmp(type, "cost-state") == 0) {
                yyjson_val *cv = yyjson_obj_get(root, "totalCostUSD");
                if (yyjson_is_num(cv)) {
                    double c = yyjson_get_num(cv);
                    if (c > max_session_cost) max_session_cost = c;
                }
            } else if (has_usage) {
                yyjson_val *msg = yyjson_obj_get(root, "message");
                yyjson_val *u = yyjson_is_obj(msg) ? yyjson_obj_get(msg, "usage") : NULL;
                if (yyjson_is_obj(u)) {
                    int64_t t = ji64(u, "input_tokens")
                              + ji64(u, "output_tokens")
                              + ji64(u, "cache_read_input_tokens")
                              + ji64(u, "cache_creation_input_tokens");
                    if (t > 0) {
                        *life_tok += t;
                        const char *ts = jstr(root, "timestamp");
                        if (ts && today_ymd && today_ymd[0] && strncmp(ts, today_ymd, 10) == 0) {
                            *today_tok += t;
                        }
                    }
                }
            }
        }
        yyjson_doc_free(doc);
    }
    *cost_usd += max_session_cost;
    fclose(f);
}

static void scan_claude_local_usage(const char *today_ymd,
                                    int64_t *out_today, int64_t *out_life, double *out_cost,
                                    mcode_mutex *abort_mu, const bool *abort_flag) {
    *out_today = 0;
    *out_life = 0;
    *out_cost = 0.0;
    const char *home = mcode_home_dir();
    if (!home || !home[0]) return;
    char root_dir[MCODE_PATH_MAX];
    int rn = snprintf(root_dir, sizeof root_dir, "%s/.claude/projects", home);
    if (rn <= 0 || (size_t)rn >= sizeof root_dir) return;

    char *line_buf = NULL;
    size_t line_cap = 0;
    int scanned = 0;
#ifndef _WIN32
    DIR *d = opendir(root_dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && scanned < 256) {
        if (ent->d_name[0] == '.') continue;
        char sub[MCODE_PATH_MAX];
        int sn = snprintf(sub, sizeof sub, "%s/%s", root_dir, ent->d_name);
        if (sn <= 0 || (size_t)sn >= sizeof sub) continue;
        DIR *sd = opendir(sub);
        if (!sd) continue;
        struct dirent *fent;
        while ((fent = readdir(sd)) != NULL && scanned < 256) {
            if (abort_mu && abort_flag) {
                mcode_mutex_lock(abort_mu);
                bool ab = *abort_flag;
                mcode_mutex_unlock(abort_mu);
                if (ab) break;
            }
            size_t flen = strlen(fent->d_name);
            if (flen < 7 || strcmp(fent->d_name + flen - 6, ".jsonl") != 0) continue;
            char fp[MCODE_PATH_MAX];
            int fn = snprintf(fp, sizeof fp, "%s/%s", sub, fent->d_name);
            if (fn <= 0 || (size_t)fn >= sizeof fp) continue;
            scan_claude_jsonl_file(fp, today_ymd, out_today, out_life, out_cost,
                                   &line_buf, &line_cap);
            ++scanned;
        }
        closedir(sd);
    }
    closedir(d);
#else
    char root_pat[MCODE_PATH_MAX + 8];
    if (snprintf(root_pat, sizeof root_pat, "%s\\*", root_dir) >= (int)sizeof root_pat) return;
    WIN32_FIND_DATAA ent;
    HANDLE hd = FindFirstFileA(root_pat, &ent);
    if (hd == INVALID_HANDLE_VALUE) return;
    do {
        if (scanned >= 256) break;
        if (ent.cFileName[0] == '.') continue;
        if (!(ent.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        char sub[MCODE_PATH_MAX];
        int sn = snprintf(sub, sizeof sub, "%s/%s", root_dir, ent.cFileName);
        if (sn <= 0 || (size_t)sn >= sizeof sub) continue;
        char sub_pat[MCODE_PATH_MAX + 12];
        if (snprintf(sub_pat, sizeof sub_pat, "%s\\*.jsonl", sub) >= (int)sizeof sub_pat) continue;
        WIN32_FIND_DATAA fent;
        HANDLE hsd = FindFirstFileA(sub_pat, &fent);
        if (hsd == INVALID_HANDLE_VALUE) continue;
        do {
            if (scanned >= 256) break;
            if (abort_mu && abort_flag) {
                mcode_mutex_lock(abort_mu);
                bool ab = *abort_flag;
                mcode_mutex_unlock(abort_mu);
                if (ab) break;
            }
            if (fent.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            size_t flen = strlen(fent.cFileName);
            if (flen < 7 || strcmp(fent.cFileName + flen - 6, ".jsonl") != 0) continue;
            char fp[MCODE_PATH_MAX];
            int fn = snprintf(fp, sizeof fp, "%s/%s", sub, fent.cFileName);
            if (fn <= 0 || (size_t)fn >= sizeof fp) continue;
            scan_claude_jsonl_file(fp, today_ymd, out_today, out_life, out_cost,
                                   &line_buf, &line_cap);
            ++scanned;
        } while (FindNextFileA(hsd, &fent));
        FindClose(hsd);
    } while (FindNextFileA(hd, &ent));
    FindClose(hd);
#endif
    free(line_buf);
}

struct mcode_claude_scan {
    mcode_thread_handle thread;
    bool thread_started;
    mcode_mutex mu;
    char today_ymd[16];
    bool abort_requested;
    bool done;
    int64_t today_tok;
    int64_t life_tok;
    double cost_usd;
};

static void *claude_scan_worker(void *arg) {
    mcode_claude_scan *s = (mcode_claude_scan *)arg;
    int64_t t_tok = 0, l_tok = 0;
    double cost = 0.0;
    scan_claude_local_usage(s->today_ymd, &t_tok, &l_tok, &cost, &s->mu, &s->abort_requested);
    mcode_mutex_lock(&s->mu);
    s->today_tok = t_tok;
    s->life_tok = l_tok;
    s->cost_usd = cost;
    s->done = true;
    mcode_mutex_unlock(&s->mu);
    return NULL;
}

static mcode_claude_scan *claude_scan_start(const char *today_ymd) {
    mcode_claude_scan *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    mcode_mutex_init(&s->mu);
    if (today_ymd) snprintf(s->today_ymd, sizeof s->today_ymd, "%s", today_ymd);
    if (!mcode_thread_create(&s->thread, claude_scan_worker, s)) {
        mcode_mutex_destroy(&s->mu);
        free(s);
        return NULL;
    }
    s->thread_started = true;
    return s;
}

static void claude_scan_destroy(mcode_claude_scan *s) {
    if (!s) return;
    mcode_mutex_lock(&s->mu);
    s->abort_requested = true;
    mcode_mutex_unlock(&s->mu);
    if (s->thread_started) {
        mcode_thread_join(s->thread);
        s->thread_started = false;
    }
    mcode_mutex_destroy(&s->mu);
    free(s);
}

struct mcode_simple_fetch {
    mcode_proc *proc;
    mcode_mutex mu;
    mcode_str stdout_buf;
    mcode_str stderr_buf;
    double started_mono;
    double timeout_sec;
    bool timed_out;
    bool finished;
    int exit_code;
};

static void on_simple_fetch_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    mcode_simple_fetch *f = (mcode_simple_fetch *)user;
    mcode_mutex_lock(&f->mu);
    mcode_str *dst = is_stderr ? &f->stderr_buf : &f->stdout_buf;
    if (dst->len < 256 * 1024) {
        mcode_str_append(dst, data, len);
    }
    mcode_mutex_unlock(&f->mu);
}

static void on_simple_fetch_exit(int exit_code, bool killed, void *user) {
    (void)killed;
    mcode_simple_fetch *f = (mcode_simple_fetch *)user;
    mcode_mutex_lock(&f->mu);
    f->exit_code = exit_code;
    f->finished = true;
    mcode_mutex_unlock(&f->mu);
}

static mcode_simple_fetch *simple_fetch_spawn(const char *const *argv, double timeout_sec) {
    mcode_simple_fetch *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    mcode_mutex_init(&f->mu);
    mcode_str_init(&f->stdout_buf);
    mcode_str_init(&f->stderr_buf);
    f->started_mono = mcode_now_mono();
    f->timeout_sec = timeout_sec > 0.0 ? timeout_sec : 12.0;
    f->proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = argv,
        .cwd = NULL,
        .merge_stderr = false,
        .open_stdin = false,
        .on_bytes = on_simple_fetch_bytes,
        .on_exit = on_simple_fetch_exit,
        .user = f,
    });
    if (!f->proc) {
        mcode_str_free(&f->stdout_buf);
        mcode_str_free(&f->stderr_buf);
        mcode_mutex_destroy(&f->mu);
        free(f);
        return NULL;
    }
    return f;
}

static bool simple_fetch_poll(mcode_simple_fetch *f) {
    if (!f) return false;
    mcode_mutex_lock(&f->mu);
    bool finished = f->finished;
    mcode_mutex_unlock(&f->mu);
    if (!finished && !f->timed_out && (mcode_now_mono() - f->started_mono) > f->timeout_sec) {
        f->timed_out = true;
        if (f->proc) mcode_proc_stop(f->proc);
    }
    return finished;
}

static void simple_fetch_destroy(mcode_simple_fetch *f) {
    if (!f) return;
    if (f->proc) {
        mcode_proc_destroy(f->proc);
        f->proc = NULL;
    }
    mcode_str_free(&f->stdout_buf);
    mcode_str_free(&f->stderr_buf);
    mcode_mutex_destroy(&f->mu);
    free(f);
}

void mcode_usage_tracker_init(mcode_usage_tracker *tracker) {
    if (!tracker) return;
    memset(tracker, 0, sizeof *tracker);
}

static void start_codex_usage_fetch(mcode_usage_tracker *tracker, const mcode_cli_status *clis) {
    if (!clis->available[APP_AGENT_CODEX] || !clis->resolved_path[APP_AGENT_CODEX][0]) return;
    if (tracker->codex_fetch) return;

    mcode_usage_fetch *f = calloc(1, sizeof *f);
    if (!f) return;
    mcode_mutex_init(&f->mu);
    mcode_str_init(&f->out_line);
    f->started_mono = mcode_now_mono();
    format_local_today_ymd(f->today_ymd, sizeof f->today_ymd);

    const char *argv[] = {
        clis->resolved_path[APP_AGENT_CODEX], "app-server", "--listen", "stdio://", NULL
    };
    f->proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = argv,
        .cwd = NULL,
        .merge_stderr = false,
        .open_stdin = true,
        .on_bytes = on_usage_fetch_bytes,
        .on_exit = on_usage_fetch_exit,
        .user = f,
    });
    if (!f->proc) {
        usage_fetch_destroy(f);
        return;
    }

    static const char k_init[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{\"clientInfo\":{\"name\":\"mcode\",\"version\":\"0.1.0\"}}}\n";
    mcode_proc_write(f->proc, k_init, sizeof k_init - 1);

    tracker->codex_fetch = f;
    tracker->quotas[APP_AGENT_CODEX].loading = true;
}

static void spawn_agy_usage_now(mcode_usage_tracker *tracker, const mcode_cli_status *clis) {
    if (!clis || !clis->available[APP_AGENT_AGY] || !clis->resolved_path[APP_AGENT_AGY][0]) {
        tracker->quotas[APP_AGENT_AGY].loading = false;
        return;
    }
    const char *argv[] = {
        clis->resolved_path[APP_AGENT_AGY], "-p", "/usage",
        "--output-format", "json", "--print-timeout", "15s", NULL
    };
    mcode_simple_fetch *f = simple_fetch_spawn(argv, 18.0);
    if (!f) {
        tracker->quotas[APP_AGENT_AGY].loading = false;
        return;
    }
    tracker->agy_fetch = f;
    tracker->quotas[APP_AGENT_AGY].loading = true;
}

static void start_agy_usage_fetch(mcode_usage_tracker *tracker, const mcode_cli_status *clis) {
    if (!clis->available[APP_AGENT_AGY] || !clis->resolved_path[APP_AGENT_AGY][0]) return;
    if (tracker->agy_fetch || tracker->agy_refresh_pending) return;
    double now = mcode_now_mono();
    double launch_at = agy_reserve_launch_slot(now);
    if (launch_at > now) {
        tracker->agy_refresh_pending = true;
        tracker->agy_launch_after_mono = launch_at;
        tracker->quotas[APP_AGENT_AGY].loading = true;
        return;
    }
    spawn_agy_usage_now(tracker, clis);
}

struct mcode_claude_limits_fetch {
    mcode_proc *proc;
    mcode_mutex mu;
    mcode_str out_line;
    double started_mono;
    bool timed_out;
    bool finished;
    mcode_provider_quota result;
};

static void claude_limits_handle_line(mcode_claude_limits_fetch *f, const char *line) {
    if (!f || !line) return;
    while (*line && isspace((unsigned char)*line)) ++line;
    if (*line != '{') return;
    yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    bool should_stop = false;
    if (yyjson_is_obj(root)) {
        const char *type = jstr(root, "type");
        if (type && strcmp(type, "control_response") == 0) {
            yyjson_val *resp = yyjson_obj_get(root, "response");
            const char *rid = yyjson_is_obj(resp) ? jstr(resp, "request_id") : NULL;
            if (!rid || strcmp(rid, "mcode_usage") == 0) {
                mcode_provider_quota parsed;
                memset(&parsed, 0, sizeof parsed);
                bool ok = mcode_agent_parse_claude_usage_json(line, strlen(line), &parsed);
                mcode_mutex_lock(&f->mu);
                if (ok || parsed.plan[0]) {
                    f->result = parsed;
                }
                mcode_mutex_unlock(&f->mu);
                should_stop = true;
            }
        }
    }
    yyjson_doc_free(doc);
    if (should_stop && f->proc) {
        mcode_proc_close_stdin(f->proc);
        mcode_proc_stop(f->proc);
    }
}

static void on_claude_limits_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    if (is_stderr) return;
    mcode_claude_limits_fetch *f = (mcode_claude_limits_fetch *)user;
    for (size_t i = 0; i < len; ++i) {
        char c = data[i];
        if (c == '\r') continue;
        if (c == '\n') {
            claude_limits_handle_line(f, mcode_str_cstr(&f->out_line));
            mcode_str_clear(&f->out_line);
        } else if (f->out_line.len < 2 * 1024 * 1024) {
            mcode_str_append(&f->out_line, &c, 1);
        }
    }
}

static void on_claude_limits_exit(int exit_code, bool killed, void *user) {
    (void)exit_code;
    (void)killed;
    mcode_claude_limits_fetch *f = (mcode_claude_limits_fetch *)user;
    if (f->out_line.len > 0) {
        claude_limits_handle_line(f, mcode_str_cstr(&f->out_line));
        mcode_str_clear(&f->out_line);
    }
    mcode_mutex_lock(&f->mu);
    f->finished = true;
    mcode_mutex_unlock(&f->mu);
}

static void claude_limits_fetch_destroy(mcode_claude_limits_fetch *f) {
    if (!f) return;
    if (f->proc) {
        mcode_proc_destroy(f->proc);
        f->proc = NULL;
    }
    mcode_str_free(&f->out_line);
    mcode_mutex_destroy(&f->mu);
    free(f);
}

static bool start_claude_limits_fetch(mcode_usage_tracker *tracker, const mcode_cli_status *clis) {
    if (!tracker || !clis) return false;
    if (!clis->available[APP_AGENT_CLAUDE] || !clis->resolved_path[APP_AGENT_CLAUDE][0]) return false;
    if (tracker->claude_limits_fetch) return true;

    mcode_claude_limits_fetch *f = calloc(1, sizeof *f);
    if (!f) return false;
    mcode_mutex_init(&f->mu);
    mcode_str_init(&f->out_line);
    f->started_mono = mcode_now_mono();

    const char *argv[] = {
        clis->resolved_path[APP_AGENT_CLAUDE], "-p",
        "--input-format", "stream-json",
        "--output-format", "stream-json",
        "--verbose",
        "--no-session-persistence",
        "--disable-slash-commands",
        "--tools", "",
        NULL
    };
    f->proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = argv,
        .cwd = NULL,
        .merge_stderr = false,
        .open_stdin = true,
        .on_bytes = on_claude_limits_bytes,
        .on_exit = on_claude_limits_exit,
        .user = f,
    });
    if (!f->proc) {
        claude_limits_fetch_destroy(f);
        return false;
    }

    static const char k_usage[] =
        "{\"type\":\"control_request\",\"request_id\":\"mcode_usage\","
        "\"request\":{\"subtype\":\"get_usage\",\"skip_behaviors\":true}}\n";
    mcode_proc_write(f->proc, k_usage, sizeof k_usage - 1);

    tracker->claude_limits_fetch = f;
    tracker->quotas[APP_AGENT_CLAUDE].loading = true;
    return true;
}

static void start_claude_usage_fetch(mcode_usage_tracker *tracker, const mcode_cli_status *clis) {
    if (!clis->available[APP_AGENT_CLAUDE] || !clis->resolved_path[APP_AGENT_CLAUDE][0]) return;
    if (tracker->claude_fetch || tracker->claude_limits_fetch) return;
    const char *argv[] = {
        clis->resolved_path[APP_AGENT_CLAUDE], "auth", "status", NULL
    };
    mcode_simple_fetch *f = simple_fetch_spawn(argv, 8.0);
    if (!f) return;
    tracker->claude_fetch = f;
    tracker->quotas[APP_AGENT_CLAUDE].loading = true;
}

void mcode_usage_tracker_refresh_agent(mcode_usage_tracker *tracker, const mcode_cli_status *clis,
                                       app_agent_kind agent) {
    if (!tracker || !clis) return;
    switch (agent) {
    case APP_AGENT_CLAUDE: start_claude_usage_fetch(tracker, clis); break;
    case APP_AGENT_CODEX:  start_codex_usage_fetch(tracker, clis); break;
    case APP_AGENT_AGY:    start_agy_usage_fetch(tracker, clis); break;
    default: break;
    }
}

void mcode_usage_tracker_refresh(mcode_usage_tracker *tracker, const mcode_cli_status *clis) {
    if (!tracker || !clis) return;
    start_codex_usage_fetch(tracker, clis);
    start_agy_usage_fetch(tracker, clis);
    start_claude_usage_fetch(tracker, clis);
}

bool mcode_usage_tracker_is_loading(const mcode_usage_tracker *tracker) {
    if (!tracker) return false;
    return tracker->codex_fetch != NULL ||
           tracker->codex_reset != NULL ||
           tracker->agy_fetch != NULL ||
           tracker->agy_refresh_pending ||
           tracker->claude_fetch != NULL ||
           tracker->claude_limits_fetch != NULL ||
           tracker->claude_scan != NULL;
}

bool mcode_usage_tracker_is_resetting_codex(const mcode_usage_tracker *tracker) {
    return tracker && tracker->codex_reset != NULL;
}

bool mcode_usage_tracker_consume_codex_reset(mcode_usage_tracker *tracker,
                                             const mcode_cli_status *clis,
                                             const char *credit_id) {
    if (!tracker || !clis) return false;
    if (!clis->available[APP_AGENT_CODEX] || !clis->resolved_path[APP_AGENT_CODEX][0]) return false;
    if (tracker->codex_reset) return false;

    mcode_reset_consume *c = calloc(1, sizeof *c);
    if (!c) return false;
    mcode_mutex_init(&c->mu);
    mcode_str_init(&c->out_line);
    c->started_mono = mcode_now_mono();

    static uint64_t s_reset_seq = 0;
    make_uuid_v4(++s_reset_seq, c, c->idempotency_key);
    if (credit_id && credit_id[0]) {
        snprintf(c->credit_id, sizeof c->credit_id, "%s", credit_id);
    }

    const char *argv[] = {
        clis->resolved_path[APP_AGENT_CODEX], "app-server", "--listen", "stdio://", NULL
    };
    c->proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = argv,
        .cwd = NULL,
        .merge_stderr = false,
        .open_stdin = true,
        .on_bytes = on_reset_consume_bytes,
        .on_exit = on_reset_consume_exit,
        .user = c,
    });
    if (!c->proc) {
        reset_consume_destroy(c);
        return false;
    }

    static const char k_init[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{\"clientInfo\":{\"name\":\"mcode\",\"version\":\"0.1.0\"}}}\n";
    mcode_proc_write(c->proc, k_init, sizeof k_init - 1);

    tracker->codex_reset = c;
    tracker->codex_reset_done = false;
    tracker->codex_reset_outcome = MCODE_RESET_OUTCOME_NONE;
    tracker->codex_reset_error[0] = '\0';
    return true;
}

bool mcode_usage_tracker_take_codex_reset_result(mcode_usage_tracker *tracker,
                                                 mcode_reset_credit_outcome *out_outcome,
                                                 char *err_out, size_t err_cap) {
    if (err_out && err_cap) err_out[0] = '\0';
    if (!tracker || !tracker->codex_reset_done) return false;
    if (out_outcome) *out_outcome = tracker->codex_reset_outcome;
    if (err_out && err_cap) {
        snprintf(err_out, err_cap, "%s", tracker->codex_reset_error);
    }
    tracker->codex_reset_done = false;
    tracker->codex_reset_outcome = MCODE_RESET_OUTCOME_NONE;
    tracker->codex_reset_error[0] = '\0';
    return true;
}

bool mcode_usage_tracker_poll(mcode_usage_tracker *tracker, const mcode_cli_status *clis) {
    if (!tracker) return false;
    bool updated = false;

    /* Launch staggered Antigravity usage refresh once its 1s slot arrives. */
    if (tracker->agy_refresh_pending && !tracker->agy_fetch && clis &&
        mcode_now_mono() >= tracker->agy_launch_after_mono) {
        tracker->agy_refresh_pending = false;
        spawn_agy_usage_now(tracker, clis);
    }

    /* 1. Codex app-server RPC fetch */
    if (tracker->codex_fetch) {
        mcode_usage_fetch *f = tracker->codex_fetch;
        mcode_mutex_lock(&f->mu);
        bool finished = f->finished;
        mcode_mutex_unlock(&f->mu);

        if (!finished) {
            if (!f->timed_out && (mcode_now_mono() - f->started_mono) > 10.0) {
                f->timed_out = true;
                if (f->proc) {
                    mcode_proc_close_stdin(f->proc);
                    mcode_proc_stop(f->proc);
                }
            }
        } else {
            mcode_provider_quota *dst = &tracker->quotas[APP_AGENT_CODEX];
            dst->loading = false;
            if (f->result.available || f->result.reset_credits_checked ||
                f->result.account_lifetime_tokens > 0 ||
                f->result.account_today_tokens > 0) {
                f->result.auth_checked = true;
                f->result.logged_in = true;
                merge_provider_quota(dst, &f->result);
                dst->updated_mono = mcode_now_mono();
                dst->updated_epoch = mcode_now_epoch();
                updated = true;
            } else if (f->result.error[0] && !dst->available) {
                snprintf(dst->error, sizeof dst->error, "%s", f->result.error);
                updated = true;
            } else if (f->timed_out && !dst->available) {
                snprintf(dst->error, sizeof dst->error, "Timed out checking Codex limits");
                updated = true;
            }
            usage_fetch_destroy(f);
            tracker->codex_fetch = NULL;
        }
    }

    /* 1b. Codex rate-limit reset credit redemption */
    if (tracker->codex_reset) {
        mcode_reset_consume *c = tracker->codex_reset;
        mcode_mutex_lock(&c->mu);
        bool finished = c->finished;
        mcode_mutex_unlock(&c->mu);

        if (!finished) {
            if (!c->timed_out && (mcode_now_mono() - c->started_mono) > 15.0) {
                c->timed_out = true;
                if (c->proc) {
                    mcode_proc_close_stdin(c->proc);
                    mcode_proc_stop(c->proc);
                }
            }
        } else {
            mcode_reset_credit_outcome final_outcome = MCODE_RESET_OUTCOME_ERROR;
            char final_err[160] = "";
            if (c->got_consume) {
                final_outcome = c->outcome;
                snprintf(final_err, sizeof final_err, "%s", c->error);
            } else if (c->outcome == MCODE_RESET_OUTCOME_ERROR && c->error[0]) {
                final_outcome = MCODE_RESET_OUTCOME_ERROR;
                snprintf(final_err, sizeof final_err, "%s", c->error);
            } else if (c->timed_out) {
                snprintf(final_err, sizeof final_err, "Timed out redeeming Codex reset credit.");
            } else {
                snprintf(final_err, sizeof final_err, "%s",
                         c->error[0] ? c->error : "Codex exited before completing reset.");
            }

            if (c->got_refresh) {
                mcode_provider_quota *dst = &tracker->quotas[APP_AGENT_CODEX];
                c->refreshed_quota.auth_checked = true;
                c->refreshed_quota.logged_in = true;
                merge_provider_quota(dst, &c->refreshed_quota);
                dst->updated_mono = mcode_now_mono();
                dst->updated_epoch = mcode_now_epoch();
            } else if (final_outcome != MCODE_RESET_OUTCOME_ERROR && clis) {
                start_codex_usage_fetch(tracker, clis);
            }

            tracker->codex_reset_done = true;
            tracker->codex_reset_outcome = final_outcome;
            snprintf(tracker->codex_reset_error, sizeof tracker->codex_reset_error, "%s", final_err);

            reset_consume_destroy(c);
            tracker->codex_reset = NULL;
            updated = true;
        }
    }

    /* 2. Antigravity `agy -p /usage --output-format json` fetch */
    if (tracker->agy_fetch && simple_fetch_poll(tracker->agy_fetch)) {
        mcode_simple_fetch *f = tracker->agy_fetch;
        mcode_provider_quota *dst = &tracker->quotas[APP_AGENT_AGY];
        dst->loading = false;

        mcode_provider_quota parsed;
        memset(&parsed, 0, sizeof parsed);
        if (f->stdout_buf.len > 0 &&
            mcode_agent_parse_agy_usage_json(mcode_str_cstr(&f->stdout_buf),
                                             f->stdout_buf.len, &parsed)) {
            merge_provider_quota(dst, &parsed);
            updated = true;
        } else if (!dst->available) {
            if (f->timed_out) {
                snprintf(dst->error, sizeof dst->error, "Timed out checking Antigravity limits");
            } else {
                snprintf(dst->error, sizeof dst->error, "Antigravity limits unavailable");
            }
            updated = true;
        }
        simple_fetch_destroy(f);
        tracker->agy_fetch = NULL;
    }

    /* 3. Claude `claude auth status` + on-demand `get_usage` limits + local session token scan */
    if (tracker->claude_fetch && simple_fetch_poll(tracker->claude_fetch)) {
        mcode_simple_fetch *f = tracker->claude_fetch;
        mcode_provider_quota *dst = &tracker->quotas[APP_AGENT_CLAUDE];
        dst->loading = false;

        mcode_provider_quota parsed;
        memset(&parsed, 0, sizeof parsed);
        if (f->stdout_buf.len > 0 &&
            mcode_agent_parse_claude_auth_json(mcode_str_cstr(&f->stdout_buf),
                                               f->stdout_buf.len, &parsed)) {
            merge_provider_quota(dst, &parsed);
            dst->updated_mono = mcode_now_mono();
            dst->updated_epoch = mcode_now_epoch();
            dst->error[0] = '\0';
            updated = true;
        } else if (f->timed_out && !dst->auth_checked) {
            snprintf(dst->error, sizeof dst->error, "Timed out checking Claude status");
            updated = true;
        }

        if (dst->logged_in && clis) {
            (void)start_claude_limits_fetch(tracker, clis);
        }

        char today_ymd[16] = "";
        format_local_today_ymd(today_ymd, sizeof today_ymd);
        if (!tracker->claude_scan) {
            tracker->claude_scan = claude_scan_start(today_ymd);
        }

        simple_fetch_destroy(f);
        tracker->claude_fetch = NULL;
    }

    if (tracker->claude_limits_fetch) {
        mcode_claude_limits_fetch *f = tracker->claude_limits_fetch;
        mcode_mutex_lock(&f->mu);
        bool finished = f->finished;
        mcode_mutex_unlock(&f->mu);

        if (!finished) {
            if (!f->timed_out && (mcode_now_mono() - f->started_mono) > 10.0) {
                f->timed_out = true;
                if (f->proc) {
                    mcode_proc_close_stdin(f->proc);
                    mcode_proc_stop(f->proc);
                }
            }
        } else {
            mcode_provider_quota *dst = &tracker->quotas[APP_AGENT_CLAUDE];
            dst->loading = false;
            if (f->result.available || f->result.plan[0]) {
                merge_provider_quota(dst, &f->result);
                dst->updated_mono = mcode_now_mono();
                dst->updated_epoch = mcode_now_epoch();
                updated = true;
            }
            claude_limits_fetch_destroy(f);
            tracker->claude_limits_fetch = NULL;
        }
    }

    if (tracker->claude_scan) {
        mcode_claude_scan *s = tracker->claude_scan;
        mcode_mutex_lock(&s->mu);
        bool done = s->done;
        int64_t today_tok = s->today_tok;
        int64_t life_tok = s->life_tok;
        double local_cost = s->cost_usd;
        mcode_mutex_unlock(&s->mu);
        if (done) {
            mcode_provider_quota *dst = &tracker->quotas[APP_AGENT_CLAUDE];
            if (today_tok != dst->account_today_tokens || life_tok != dst->account_lifetime_tokens ||
                local_cost > dst->account_cost_usd) {
                dst->account_today_tokens = today_tok;
                dst->account_lifetime_tokens = life_tok;
                if (local_cost > 0.0) dst->account_cost_usd = local_cost;
                updated = true;
            }
            claude_scan_destroy(s);
            tracker->claude_scan = NULL;
        }
    }

    return updated;
}

void mcode_usage_tracker_begin_shutdown(mcode_usage_tracker *tracker) {
    if (!tracker) return;
    if (tracker->codex_fetch && tracker->codex_fetch->proc) {
        mcode_proc_kill(tracker->codex_fetch->proc);
    }
    if (tracker->codex_reset && tracker->codex_reset->proc) {
        mcode_proc_kill(tracker->codex_reset->proc);
    }
    if (tracker->agy_fetch && tracker->agy_fetch->proc) {
        mcode_proc_kill(tracker->agy_fetch->proc);
    }
    tracker->agy_refresh_pending = false;
    tracker->agy_launch_after_mono = 0.0;
    if (tracker->claude_fetch && tracker->claude_fetch->proc) {
        mcode_proc_kill(tracker->claude_fetch->proc);
    }
    if (tracker->claude_limits_fetch && tracker->claude_limits_fetch->proc) {
        mcode_proc_kill(tracker->claude_limits_fetch->proc);
    }
    if (tracker->claude_scan) {
        mcode_mutex_lock(&tracker->claude_scan->mu);
        tracker->claude_scan->abort_requested = true;
        mcode_mutex_unlock(&tracker->claude_scan->mu);
    }
}

void mcode_usage_tracker_free(mcode_usage_tracker *tracker) {
    if (!tracker) return;
    if (tracker->codex_fetch) {
        usage_fetch_destroy(tracker->codex_fetch);
        tracker->codex_fetch = NULL;
    }
    if (tracker->codex_reset) {
        reset_consume_destroy(tracker->codex_reset);
        tracker->codex_reset = NULL;
    }
    if (tracker->agy_fetch) {
        simple_fetch_destroy(tracker->agy_fetch);
        tracker->agy_fetch = NULL;
    }
    if (tracker->claude_fetch) {
        simple_fetch_destroy(tracker->claude_fetch);
        tracker->claude_fetch = NULL;
    }
    if (tracker->claude_limits_fetch) {
        claude_limits_fetch_destroy(tracker->claude_limits_fetch);
        tracker->claude_limits_fetch = NULL;
    }
    if (tracker->claude_scan) {
        claude_scan_destroy(tracker->claude_scan);
        tracker->claude_scan = NULL;
    }
    tracker->agy_refresh_pending = false;
    tracker->codex_reset_done = false;
    tracker->codex_reset_outcome = MCODE_RESET_OUTCOME_NONE;
    tracker->codex_reset_error[0] = '\0';
    for (int i = 0; i < APP_AGENT_COUNT; ++i) {
        tracker->quotas[i].loading = false;
    }
}

/* ============================================================================
 * Live Provider Slash Command Catalog
 * (Claude Code control_request:initialize, Antigravity ACP available_commands_update,
 *  Codex built-in RPC/mode commands + live app-server skills/list)
 * ============================================================================ */

enum { MCODE_CMD_LINE_MAX_BYTES = 2 * 1024 * 1024 };

static bool normalize_cmd_name(const char *raw, char *out, size_t cap) {
    if (!raw || !out || cap < 3) return false;
    while (*raw && isspace((unsigned char)*raw)) ++raw;
    if (*raw == '/') ++raw;
    size_t len = strlen(raw);
    while (len > 0 && isspace((unsigned char)raw[len - 1])) --len;
    if (len == 0 || (len >= 2 && raw[0] == '_' && raw[1] == '_') || len + 2 > cap) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)raw[i];
        if (c <= 0x20 || c == 0x7F) return false;
    }
    out[0] = '/';
    memcpy(out + 1, raw, len);
    out[len + 1] = '\0';
    return true;
}

static void normalize_cmd_text(const char *raw, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!raw || !raw[0] || cap < sizeof "…") return;
    size_t w = 0;
    bool in_ws = true;
    const char *p = raw;
    for (; *p && w + 1 < cap; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!in_ws && w + 1 < cap) { out[w++] = ' '; in_ws = true; }
        } else {
            out[w++] = (char)c;
            in_ws = false;
        }
    }
    p += strspn(p, " \t\r\n");
    if (*p) {
        w = cap - sizeof "…";
        while (w && ((unsigned char)out[w] & 0xC0) == 0x80) --w;
        while (w && out[w - 1] == ' ') --w;
        memcpy(out + w, "…", sizeof "…");
        return;
    }
    while (w > 0 && out[w - 1] == ' ') --w;
    out[w] = '\0';
}

static void cmd_append_unique(mcode_provider_cmd *out, int *count_io, int max_out,
                              const char *name, const char *desc,
                              const char *hint, const char *skill_path) {
    if (*count_io >= max_out) return;
    char norm[MCODE_CMD_NAME_MAX];
    if (!normalize_cmd_name(name, norm, sizeof norm)) return;
    for (int i = 0; i < *count_io; ++i) {
        if (str_eq_ci_local(out[i].cmd, norm)) return;
    }
    mcode_provider_cmd *dst = &out[(*count_io)++];
    memset(dst, 0, sizeof *dst);
    snprintf(dst->cmd, sizeof dst->cmd, "%s", norm);
    normalize_cmd_text(desc, dst->desc, sizeof dst->desc);
    normalize_cmd_text(hint, dst->arg_hint, sizeof dst->arg_hint);
    if (skill_path && strlen(skill_path) < sizeof dst->skill_path) strcpy(dst->skill_path, skill_path);
}

/* shortcut: read plain, quoted and indented frontmatter values, use a YAML parser if richer metadata is needed. */
static void read_skill_header(char *text, const char **name, const char **desc) {
    if (strncmp(text, "\xef\xbb\xbf", 3) == 0) text += 3;
    if (strncmp(text, "---\n", 4) != 0 && strncmp(text, "---\r\n", 5) != 0) return;
    char *line = strchr(text, '\n') + 1;
    char *end = strstr(line, "\n---");
    if (!end) return;
    *end = '\0';
    while (line < end) {
        char *next = strchr(line, '\n');
        if (!next) next = end;
        bool is_name = strncmp(line, "name:", 5) == 0;
        if (is_name || strncmp(line, "description:", 12) == 0) {
            char *value = line + (is_name ? 5 : 12);
            value += strspn(value, " \t");
            if (next < end && (next[1] == ' ' || next[1] == '\t')) {
                if (*value == '>' || *value == '|') value = next + 1;
                while (next < end && (next[1] == ' ' || next[1] == '\t')) {
                    next = strchr(next + 1, '\n');
                    if (!next) next = end;
                }
            }
            char *tail = next;
            while (tail > value && isspace((unsigned char)tail[-1])) --tail;
            if (tail - value >= 2 && (*value == '"' || *value == '\'') && tail[-1] == *value) {
                ++value;
                --tail;
            }
            *tail = '\0';
            if (is_name && *value) *name = value;
            if (!is_name) *desc = value;
        }
        line = next + 1;
    }
}

static void append_skill_dir(const char *base, const char *dir, mcode_provider_cmd *out,
                             int *count, int max_out) {
    char path[MCODE_PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", base, dir) >= (int)sizeof path) return;
    mcode_file_tree tree;
    mcode_file_tree_init(&tree);
    mcode_file_tree_refresh(&tree, path, false, NULL, 0);
    for (int i = 0; i < tree.count && *count < max_out; ++i) {
        const char *folder = tree.nodes[i].name;
        if (folder[0] == '.') continue;
        char rel[512], full[MCODE_PATH_MAX];
        snprintf(rel, sizeof rel, "%s/%s/SKILL.md", dir, folder);
        if (snprintf(full, sizeof full, "%s/%s", base, rel) >= (int)sizeof full) continue;
        char *text = NULL;
        if (!mcode_file_read_preview_ex(base, rel, 16384, &text, NULL, NULL, NULL, NULL)) continue;
        if (text && *text) {
            const char *name = folder, *desc = NULL;
            read_skill_header(text, &name, &desc);
            cmd_append_unique(out, count, max_out, name, desc, NULL, full);
        }
        free(text);
    }
    mcode_file_tree_free(&tree);
}

static const char *const skill_dirs[] = { ".agents/skills", ".codex/skills", ".claude/skills", ".gemini/skills" };

int mcode_agent_list_local_skills(int source, const char *workdir, const char *home,
                                  mcode_provider_cmd *out, int max_out) {
    if (!out || max_out <= 0 || source < 0 || source >= MCODE_SKILLS_COUNT) return 0;
    const char *bases[] = { workdir, home };
    int count = 0;
    for (int i = 0; i < 2; ++i) {
        if (!bases[i] || !bases[i][0]) continue;
        append_skill_dir(bases[i], skill_dirs[source], out, &count, max_out);
    }
    return count;
}

/* Provider paths are untrusted. Only allow direct children of known skill directories. */
static const char *skill_base(int source, const char *workdir, const char *path, char *rel) {
    if (source < 0 || source >= MCODE_SKILLS_COUNT || !path || strlen(path) >= MCODE_PATH_MAX) return NULL;
    const char *bases[] = { workdir, mcode_home_dir() };
    for (int i = 0; i < 2; ++i) {
        const char *base = bases[i];
        if (!base || !*base) continue;
        size_t n = strlen(base);
#ifdef _WIN32
        if (_strnicmp(path, base, n) || (path[n] != '/' && path[n] != '\\')) continue;
        strcpy(rel, path + n + 1);
        for (char *p = rel; *p; ++p) if (*p == '\\') *p = '/';
#else
        if (strncmp(path, base, n) || path[n] != '/') continue;
        strcpy(rel, path + n + 1);
#endif
        if (strchr(rel, '\\') || strchr(rel, ':') || !mcode_rel_path_is_safe(rel)) continue;
        size_t len = strlen(skill_dirs[source]);
        if (strncmp(rel, skill_dirs[source], len) || rel[len] != '/') continue;
        const char *name = rel + len + 1;
        const char *end = strchr(name, '/');
        if (*name != '.' && end && end[-1] != '.' && end[-1] != ' ' && !strcmp(end, "/SKILL.md"))
            return base;
    }
    return NULL;
}

bool mcode_agent_is_local_skill(int source, const char *workdir, const char *path) {
    char rel[MCODE_PATH_MAX];
    return skill_base(source, workdir, path, rel) != NULL;
}

bool mcode_agent_delete_skill(int source, const char *workdir, const char *path, char *err, size_t err_cap) {
    char rel[MCODE_PATH_MAX], full[MCODE_PATH_MAX];
    const char *base = skill_base(source, workdir, path, rel);
    if (base && mcode_file_stat(base, rel, NULL, NULL, NULL)) {
        strcpy(full, path);
        /* A linked skills directory could redirect deletion elsewhere within the same home. */
        for (char *p = full + strlen(base) + 1; ; ++p) {
            if (*p && *p != '/' && *p != '\\') continue;
            char saved = *p;
            *p = '\0';
            if (mcode_file_is_symlink(full)) break;
            if (!saved) {
                *strrchr(rel, '/') = '\0';
                return mcode_file_delete(base, rel, err, err_cap);
            }
            *p = saved;
        }
    }
    if (err && err_cap) snprintf(err, err_cap, "Cannot delete a missing, linked or managed skill.");
    return false;
}

static int parse_claude_commands_val(yyjson_val *root, mcode_provider_cmd *out, int max_out) {
    if (!root || !out || max_out <= 0) return 0;
    yyjson_val *arr = yyjson_is_arr(root) ? root : yyjson_obj_get(root, "commands");
    if (!yyjson_is_arr(arr) && yyjson_is_obj(root)) {
        yyjson_val *resp = yyjson_obj_get(root, "response");
        if (yyjson_is_obj(resp)) {
            arr = yyjson_obj_get(resp, "commands");
            if (!yyjson_is_arr(arr)) {
                yyjson_val *inner = yyjson_obj_get(resp, "response");
                if (yyjson_is_obj(inner)) arr = yyjson_obj_get(inner, "commands");
            }
        }
    }
    if (!yyjson_is_arr(arr)) return 0;
    int count = 0;
    size_t idx, max;
    yyjson_val *item;
    yyjson_arr_foreach(arr, idx, max, item) {
        if (!yyjson_is_obj(item)) continue;
        const char *hint = jstr(item, "argumentHint");
        if (!hint || !hint[0]) hint = jstr(item, "argument_hint");
        cmd_append_unique(out, &count, max_out, jstr(item, "name"), jstr(item, "description"), hint, NULL);
    }
    return count;
}

static void append_codex_skills_arr(yyjson_val *skills, mcode_provider_cmd *out,
                                    int *count_io, int max_out) {
    if (!yyjson_is_arr(skills)) return;
    size_t si, smax;
    yyjson_val *sk;
    yyjson_arr_foreach(skills, si, smax, sk) {
        if (*count_io >= max_out || !yyjson_is_obj(sk)) continue;
        yyjson_val *en = yyjson_obj_get(sk, "enabled");
        if (yyjson_is_bool(en) && !yyjson_get_bool(en)) continue;
        yyjson_val *iface = yyjson_obj_get(sk, "interface");
        const char *desc = yyjson_is_obj(iface) ? jstr(iface, "shortDescription") : NULL;
        if (!desc || !desc[0]) desc = jstr(sk, "shortDescription");
        if (!desc || !desc[0]) desc = jstr(sk, "description");
        cmd_append_unique(out, count_io, max_out, jstr(sk, "name"), desc, NULL, jstr(sk, "path"));
    }
}

static int append_codex_skills_val(yyjson_val *root, mcode_provider_cmd *out,
                                   int *count_io, int max_out) {
    if (!root || !out || !count_io || max_out <= 0) return 0;
    int start_cnt = *count_io;
    if (yyjson_is_arr(root)) {
        append_codex_skills_arr(root, out, count_io, max_out);
    } else if (yyjson_is_obj(root)) {
        yyjson_val *res = yyjson_obj_get(root, "result");
        yyjson_val *obj = yyjson_is_obj(res) ? res : root;
        yyjson_val *data_arr = yyjson_obj_get(obj, "data");
        if (yyjson_is_arr(data_arr)) {
            size_t di, dmax;
            yyjson_val *entry;
            yyjson_arr_foreach(data_arr, di, dmax, entry) {
                if (yyjson_is_obj(entry)) {
                    append_codex_skills_arr(yyjson_obj_get(entry, "skills"), out, count_io, max_out);
                }
            }
        } else {
            append_codex_skills_arr(yyjson_obj_get(obj, "skills"), out, count_io, max_out);
        }
    }
    return *count_io - start_cnt;
}

static int parse_codex_skills_val(yyjson_val *root, mcode_provider_cmd *out, int max_out) {
    int count = 0;
    (void)append_codex_skills_val(root, out, &count, max_out);
    return count;
}

/* Codex app-server has no slash-command list RPC (only skills/list); expose its native
 * RPC and mode commands alongside dynamically fetched skills. */
int mcode_agent_codex_builtin_commands(mcode_provider_cmd *out, int max_out) {
    static const struct { const char *cmd, *desc, *arg_hint; } k_codex_builtins[] = {
        { "/review",  "Review current changes and find issues",               "[branch|commit|prompt]" },
        { "/compact", "Summarize conversation to free up context",            "" },
        { "/plan",    "Switch to Plan mode",                                  "[prompt]" },
        { "/goal",    "Set or view the goal for a long-running task",         "[objective|clear]" },
        { "/fast",    "Toggle Fast mode",                                     "[on|off]" },
        { "/init",    "Create an AGENTS.md file with instructions for Codex", "" },
        { "/mcp",     "List configured MCP servers and tools",                "" },
        { "/shell",   "Run a shell command in the thread environment",        "<command>" },
    };
    int total = (int)(sizeof k_codex_builtins / sizeof k_codex_builtins[0]);
    if (!out || max_out <= 0) return total;
    int n = total < max_out ? total : max_out;
    for (int i = 0; i < n; ++i) {
        memset(&out[i], 0, sizeof out[i]);
        snprintf(out[i].cmd, sizeof out[i].cmd, "%s", k_codex_builtins[i].cmd);
        snprintf(out[i].desc, sizeof out[i].desc, "%s", k_codex_builtins[i].desc);
        snprintf(out[i].arg_hint, sizeof out[i].arg_hint, "%s", k_codex_builtins[i].arg_hint);
    }
    return n;
}

static bool split_leading_slash_cmd(const char *src, char *cmd_out, size_t cmd_cap,
                                    const char **args_out) {
    if (cmd_out && cmd_cap) cmd_out[0] = '\0';
    if (args_out) *args_out = "";
    if (!src) return false;
    const char *p = src;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p != '/') return false;
    size_t tlen = 0;
    while (p[tlen] && !isspace((unsigned char)p[tlen])) {
        if (tlen + 1 >= cmd_cap) return false;
        ++tlen;
    }
    if (tlen <= 1) return false;
    if (cmd_out && cmd_cap) { memcpy(cmd_out, p, tlen); cmd_out[tlen] = '\0'; }
    if (args_out) {
        const char *r = p + tlen;
        while (*r == ' ' || *r == '\t') ++r;
        *args_out = r;
    }
    return true;
}

bool mcode_agent_is_codex_rpc_command(const char *prompt) {
    char cmd[MCODE_CMD_NAME_MAX];
    if (!split_leading_slash_cmd(prompt, cmd, sizeof cmd, NULL)) return false;
    return str_eq_ci_local(cmd, "/review") || str_eq_ci_local(cmd, "/compact") ||
           str_eq_ci_local(cmd, "/goal") || str_eq_ci_local(cmd, "/shell") ||
           str_eq_ci_local(cmd, "/mcp");
}

static int parse_agy_commands_val(yyjson_val *root, mcode_provider_cmd *out, int max_out) {
    if (!root || !out || max_out <= 0) return 0;
    yyjson_val *arr = yyjson_is_arr(root) ? root : NULL;
    if (!arr && yyjson_is_obj(root)) {
        arr = yyjson_obj_get(root, "availableCommands");
        if (!yyjson_is_arr(arr)) arr = yyjson_obj_get(root, "available_commands");
        if (!yyjson_is_arr(arr)) {
            yyjson_val *params = yyjson_obj_get(root, "params");
            yyjson_val *upd = yyjson_is_obj(params) ? yyjson_obj_get(params, "update") : yyjson_obj_get(root, "update");
            if (yyjson_is_obj(upd)) {
                arr = yyjson_obj_get(upd, "availableCommands");
                if (!yyjson_is_arr(arr)) arr = yyjson_obj_get(upd, "available_commands");
            }
        }
    }
    if (!yyjson_is_arr(arr)) return 0;
    int count = 0;
    size_t idx, max;
    yyjson_val *item;
    yyjson_arr_foreach(arr, idx, max, item) {
        if (!yyjson_is_obj(item)) continue;
        yyjson_val *inp = yyjson_obj_get(item, "input");
        cmd_append_unique(out, &count, max_out, jstr(item, "name"), jstr(item, "description"),
                          yyjson_is_obj(inp) ? jstr(inp, "hint") : NULL, NULL);
    }
    return count;
}

int mcode_agent_parse_claude_commands_json(const char *json, size_t len, mcode_provider_cmd *out, int max_out) {
    if (!json || len == 0 || !out || max_out <= 0) return 0;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return 0;
    int n = parse_claude_commands_val(yyjson_doc_get_root(doc), out, max_out);
    yyjson_doc_free(doc);
    return n;
}

int mcode_agent_parse_codex_skills_json(const char *json, size_t len, mcode_provider_cmd *out, int max_out) {
    if (!json || len == 0 || !out || max_out <= 0) return 0;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return 0;
    int n = parse_codex_skills_val(yyjson_doc_get_root(doc), out, max_out);
    yyjson_doc_free(doc);
    return n;
}

int mcode_agent_parse_agy_commands_json(const char *json, size_t len, mcode_provider_cmd *out, int max_out) {
    if (!json || len == 0 || !out || max_out <= 0) return 0;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return 0;
    int n = parse_agy_commands_val(yyjson_doc_get_root(doc), out, max_out);
    yyjson_doc_free(doc);
    return n;
}

struct mcode_cmd_fetch {
    app_agent_kind agent;
    mcode_proc *proc;
    mcode_mutex mu;
    mcode_str out_line;
    char cwd[MCODE_PATH_MAX];
    char agy_session_id[MCODE_SESSION_MAX];
    double started_mono;
    double agy_session_opened_at;
    bool sent_stage2, got_commands, timed_out, finished, discard;
    mcode_provider_cmd *cmds;
    int cmd_count;
};

static void cmd_fetch_send_rpc(mcode_proc *proc, int id, const char *method,
                               const char *k1, const char *v1, bool v1_is_arr) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", id);
    yyjson_mut_obj_add_str(doc, root, "method", method);
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    if (k1 && v1 && v1[0]) {
        if (v1_is_arr) {
            yyjson_mut_val *arr = yyjson_mut_arr(doc);
            yyjson_mut_arr_add_strcpy(doc, arr, v1);
            yyjson_mut_obj_add_val(doc, params, k1, arr);
        } else {
            yyjson_mut_obj_add_strcpy(doc, params, k1, v1);
        }
    }
    if (strcmp(method, "skills/list") == 0) {
        yyjson_mut_obj_add_bool(doc, params, "forceReload", false);
    } else if (strcmp(method, "session/new") == 0) {
        yyjson_mut_obj_add_val(doc, params, "mcpServers", yyjson_mut_arr(doc));
    }
    yyjson_mut_obj_add_val(doc, root, "params", params);
    send_json_doc(proc, doc);
    yyjson_mut_doc_free(doc);
}

static void cmd_fetch_store_locked(mcode_cmd_fetch *f, mcode_provider_cmd *parsed, int cnt) {
    free(f->cmds);
    f->cmds = parsed;
    f->cmd_count = cnt;
    f->got_commands = (parsed != NULL);
}

static void cmd_fetch_handle_line(mcode_cmd_fetch *f, const char *line) {
    if (!f || !line) return;
    while (*line && isspace((unsigned char)*line)) ++line;
    if (*line != '{') return;
    yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) { yyjson_doc_free(doc); return; }

    bool should_stage2 = false, should_stop = false;
    char close_sid[MCODE_SESSION_MAX] = "";

    if (f->agent == APP_AGENT_CLAUDE) {
        const char *type = jstr(root, "type");
        if (type && strcmp(type, "control_response") == 0) {
            yyjson_val *resp = yyjson_obj_get(root, "response");
            const char *rid = yyjson_is_obj(resp) ? jstr(resp, "request_id") : NULL;
            if (!rid || strcmp(rid, "mcode_cmds") == 0) {
                const char *sub = yyjson_is_obj(resp) ? jstr(resp, "subtype") : NULL;
                if (!sub || strcmp(sub, "error") != 0) {
                    mcode_provider_cmd *parsed = calloc(MCODE_MAX_PROVIDER_COMMANDS, sizeof *parsed);
                    int cnt = parsed ? parse_claude_commands_val(root, parsed, MCODE_MAX_PROVIDER_COMMANDS) : 0;
                    mcode_mutex_lock(&f->mu);
                    cmd_fetch_store_locked(f, parsed, cnt);
                    mcode_mutex_unlock(&f->mu);
                }
                should_stop = true;
            }
        }
    } else if (f->agent == APP_AGENT_CODEX) {
        yyjson_val *id_v = yyjson_obj_get(root, "id");
        if (yyjson_is_int(id_v)) {
            int64_t rid = yyjson_get_sint(id_v);
            yyjson_val *err_v = yyjson_obj_get(root, "error");
            if (rid == 1) {
                if (err_v) {
                    should_stop = true;
                } else {
                    mcode_mutex_lock(&f->mu);
                    if (!f->sent_stage2) { f->sent_stage2 = true; should_stage2 = true; }
                    mcode_mutex_unlock(&f->mu);
                }
            } else if (rid == 2) {
                mcode_provider_cmd *parsed = calloc(MCODE_MAX_PROVIDER_COMMANDS, sizeof *parsed);
                int cnt = parsed ? mcode_agent_codex_builtin_commands(parsed, MCODE_MAX_PROVIDER_COMMANDS) : 0;
                if (parsed && !err_v) {
                    (void)append_codex_skills_val(root, parsed, &cnt, MCODE_MAX_PROVIDER_COMMANDS);
                }
                mcode_mutex_lock(&f->mu);
                cmd_fetch_store_locked(f, parsed, cnt);
                mcode_mutex_unlock(&f->mu);
                should_stop = true;
            }
        }
    } else if (f->agent == APP_AGENT_AGY) {
        const char *method = jstr(root, "method");
        yyjson_val *id_v = yyjson_obj_get(root, "id");
        if (!method && yyjson_is_int(id_v)) {
            int64_t rid = yyjson_get_sint(id_v);
            yyjson_val *err_v = yyjson_obj_get(root, "error");
            yyjson_val *res_v = yyjson_obj_get(root, "result");
            if (rid == 1) {
                if (err_v) {
                    should_stop = true;
                } else {
                    mcode_mutex_lock(&f->mu);
                    if (!f->sent_stage2) { f->sent_stage2 = true; should_stage2 = true; }
                    mcode_mutex_unlock(&f->mu);
                }
            } else if (rid == 2) {
                if (err_v) {
                    should_stop = true;
                } else {
                    const char *sid = yyjson_is_obj(res_v) ? jstr(res_v, "sessionId") : NULL;
                    mcode_mutex_lock(&f->mu);
                    if (sid && sid[0]) snprintf(f->agy_session_id, sizeof f->agy_session_id, "%s", sid);
                    f->agy_session_opened_at = mcode_now_mono();
                    if (f->got_commands) {
                        snprintf(close_sid, sizeof close_sid, "%s", f->agy_session_id);
                        should_stop = true;
                    }
                    mcode_mutex_unlock(&f->mu);
                }
            }
        } else if (method && strcmp(method, "session/update") == 0) {
            yyjson_val *params = yyjson_obj_get(root, "params");
            yyjson_val *upd = yyjson_is_obj(params) ? yyjson_obj_get(params, "update") : NULL;
            const char *su = yyjson_is_obj(upd) ? jstr(upd, "sessionUpdate") : NULL;
            if (su && strcmp(su, "available_commands_update") == 0) {
                mcode_provider_cmd *parsed = calloc(MCODE_MAX_PROVIDER_COMMANDS, sizeof *parsed);
                int cnt = parsed ? parse_agy_commands_val(upd, parsed, MCODE_MAX_PROVIDER_COMMANDS) : 0;
                const char *sid = yyjson_is_obj(params) ? jstr(params, "sessionId") : NULL;
                mcode_mutex_lock(&f->mu);
                cmd_fetch_store_locked(f, parsed, cnt);
                if (sid && sid[0] && !f->agy_session_id[0]) {
                    snprintf(f->agy_session_id, sizeof f->agy_session_id, "%s", sid);
                }
                snprintf(close_sid, sizeof close_sid, "%s", f->agy_session_id);
                mcode_mutex_unlock(&f->mu);
                should_stop = true;
            }
        }
    }

    yyjson_doc_free(doc);

    if (should_stage2 && f->proc) {
        if (f->agent == APP_AGENT_CODEX) {
            static const char k_inited[] = "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\"}\n";
            mcode_proc_write(f->proc, k_inited, sizeof k_inited - 1);
            cmd_fetch_send_rpc(f->proc, 2, "skills/list", "cwds", f->cwd, true);
        } else if (f->agent == APP_AGENT_AGY) {
            cmd_fetch_send_rpc(f->proc, 2, "session/new", "cwd", f->cwd[0] ? f->cwd : ".", false);
        }
    } else if (should_stop && f->proc) {
        if (f->agent == APP_AGENT_AGY && close_sid[0]) {
            cmd_fetch_send_rpc(f->proc, 3, "session/close", "sessionId", close_sid, false);
        }
        mcode_proc_close_stdin(f->proc);
        mcode_proc_stop(f->proc);
    }
}

static void on_cmd_fetch_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    if (is_stderr) return;
    mcode_cmd_fetch *f = (mcode_cmd_fetch *)user;
    for (size_t i = 0; i < len; ++i) {
        if (data[i] == '\n') {
            cmd_fetch_handle_line(f, mcode_str_cstr(&f->out_line));
            mcode_str_clear(&f->out_line);
        } else if (f->out_line.len < MCODE_CMD_LINE_MAX_BYTES) {
            mcode_str_append(&f->out_line, &data[i], 1);
        }
    }
}

static void on_cmd_fetch_exit(int exit_code, bool killed, void *user) {
    (void)exit_code;
    (void)killed;
    mcode_cmd_fetch *f = (mcode_cmd_fetch *)user;
    if (f->out_line.len > 0) {
        cmd_fetch_handle_line(f, mcode_str_cstr(&f->out_line));
        mcode_str_clear(&f->out_line);
    }
    mcode_mutex_lock(&f->mu);
    f->finished = true;
    mcode_mutex_unlock(&f->mu);
}

static void cmd_fetch_destroy(mcode_cmd_fetch *f) {
    if (!f) return;
    if (f->proc) mcode_proc_destroy(f->proc);
    mcode_str_free(&f->out_line);
    free(f->cmds);
    mcode_mutex_destroy(&f->mu);
    free(f);
}

static bool launch_cmd_fetch_now(mcode_command_catalog *cat, const mcode_cli_status *clis,
                                 app_agent_kind agent, const char *cwd) {
    if (!cat || !clis || agent < 0 || agent >= APP_AGENT_COUNT) return false;
    if (!clis->available[agent] || !clis->resolved_path[agent][0]) return false;
    if (cat->fetch[agent]) return true;

    mcode_cmd_fetch *f = calloc(1, sizeof *f);
    if (!f) return false;
    f->agent = agent;
    f->started_mono = mcode_now_mono();
    if (cwd && cwd[0]) mcode_normalize_path(f->cwd, sizeof f->cwd, cwd);
    mcode_mutex_init(&f->mu);
    mcode_str_init(&f->out_line);

    const char *argv[8];
    int n = 0;
    argv[n++] = clis->resolved_path[agent];
    if (agent == APP_AGENT_CLAUDE) {
        argv[n++] = "--output-format"; argv[n++] = "stream-json";
        argv[n++] = "--input-format";  argv[n++] = "stream-json";
        argv[n++] = "--verbose";
    } else if (agent == APP_AGENT_CODEX) {
        argv[n++] = "app-server"; argv[n++] = "--listen"; argv[n++] = "stdio://";
    } else {
        argv[n++] = "acp"; argv[n++] = "--stdio";
    }
    argv[n] = NULL;

    f->proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = argv, .cwd = f->cwd[0] ? f->cwd : NULL,
        .merge_stderr = false, .open_stdin = true,
        .on_bytes = on_cmd_fetch_bytes, .on_exit = on_cmd_fetch_exit, .user = f,
    });
    if (!f->proc) {
        cmd_fetch_destroy(f);
        cat->retry_after[agent] = mcode_now_mono() + 10.0;
        return false;
    }

    static const char *const k_init_frames[APP_AGENT_COUNT] = {
        "{\"type\":\"control_request\",\"request_id\":\"mcode_cmds\",\"request\":{\"subtype\":\"initialize\"}}\n",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"clientInfo\":{\"name\":\"mcode\",\"version\":\"0.1.0\"},\"capabilities\":{\"experimentalApi\":true}}}\n",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":1,\"clientCapabilities\":{},\"clientInfo\":{\"name\":\"mcode\",\"version\":\"0.1.0\"}}}\n",
    };
    if (agent == APP_AGENT_AGY) agy_note_immediate_launch(mcode_now_mono());
    mcode_proc_write(f->proc, k_init_frames[agent], strlen(k_init_frames[agent]));

    cat->fetch[agent] = f;
    cat->loading[agent] = true;
    return true;
}

void mcode_command_catalog_init(mcode_command_catalog *cat) {
    if (cat) memset(cat, 0, sizeof *cat);
}

void mcode_command_catalog_forget_skill(mcode_command_catalog *cat, int source, const char *path) {
    app_agent_kind agent = source == MCODE_SKILLS_CLAUDE ? APP_AGENT_CLAUDE : APP_AGENT_CODEX;
    if (cat->fetch[agent]) cat->fetch[agent]->discard = true;
    if (agent == APP_AGENT_CLAUDE) {
        /* Claude's command list has names but no skill paths. */
        cat->count[agent] = 0;
        mcode_command_catalog_invalidate(cat, agent);
        return;
    }
    mcode_provider_cmd *items = cat->items[agent];
    for (int i = cat->count[agent] - 1; i >= 0; --i) {
        if (strcmp(items[i].skill_path, path)) continue;
        --cat->count[agent];
        memmove(items + i, items + i + 1, (size_t)(cat->count[agent] - i) * sizeof *items);
    }
}

void mcode_command_catalog_invalidate(mcode_command_catalog *cat, app_agent_kind agent) {
    if (!cat) return;
    int lo = (agent >= 0 && agent < APP_AGENT_COUNT) ? (int)agent : 0;
    int hi = (agent >= 0 && agent < APP_AGENT_COUNT) ? (int)agent + 1 : (int)APP_AGENT_COUNT;
    for (int i = lo; i < hi; ++i) {
        cat->loaded[i] = false;
        cat->retry_after[i] = 0.0;
    }
}

void mcode_command_catalog_set(mcode_command_catalog *cat, app_agent_kind agent,
                               const char *workdir,
                               const mcode_provider_cmd *cmds, int count) {
    if (!cat || agent < 0 || agent >= APP_AGENT_COUNT) return;
    if (count < 0) count = 0;
    if (count > MCODE_MAX_PROVIDER_COMMANDS) count = MCODE_MAX_PROVIDER_COMMANDS;
    mcode_provider_cmd *copy = NULL;
    if (count > 0 && cmds) {
        copy = malloc((size_t)count * sizeof *copy);
        if (!copy) return;
        memcpy(copy, cmds, (size_t)count * sizeof *copy);
    }
    free(cat->items[agent]);
    cat->items[agent] = copy;
    cat->count[agent] = copy ? count : 0;
    if (workdir && workdir[0]) mcode_normalize_path(cat->workdir[agent], sizeof cat->workdir[agent], workdir);
    else cat->workdir[agent][0] = '\0';
    cat->loaded[agent] = true;
    cat->retry_after[agent] = 0.0;
}

void mcode_command_catalog_refresh(mcode_command_catalog *cat, const mcode_cli_status *clis,
                                   app_agent_kind agent, const char *workdir) {
    if (!cat || !clis || agent < 0 || agent >= APP_AGENT_COUNT) return;
    if (!clis->available[agent] || !clis->resolved_path[agent][0]) return;

    char norm_wd[MCODE_PATH_MAX] = "";
    if (workdir && workdir[0]) mcode_normalize_path(norm_wd, sizeof norm_wd, workdir);

    if (cat->fetch[agent]) {
        if (strcmp(cat->fetch[agent]->cwd, norm_wd) == 0) return;
        if (cat->fetch[agent]->proc) mcode_proc_kill(cat->fetch[agent]->proc);
        cmd_fetch_destroy(cat->fetch[agent]);
        cat->fetch[agent] = NULL;
    }
    if (strcmp(cat->workdir[agent], norm_wd) != 0) {
        free(cat->items[agent]);
        cat->items[agent] = NULL;
        cat->count[agent] = 0;
        snprintf(cat->workdir[agent], sizeof cat->workdir[agent], "%s", norm_wd);
        cat->loaded[agent] = false;
    }

    cat->retry_after[agent] = 0.0;
    if (agent == APP_AGENT_AGY) {
        double now = mcode_now_mono();
        double slot = agy_reserve_launch_slot(now);
        if (slot > now + 0.001) {
            cat->launch_pending[agent] = true;
            cat->launch_after_mono[agent] = slot;
            snprintf(cat->pending_cwd[agent], sizeof cat->pending_cwd[agent], "%s", norm_wd);
            cat->loading[agent] = true;
            return;
        }
    }
    cat->launch_pending[agent] = false;
    (void)launch_cmd_fetch_now(cat, clis, agent, norm_wd);
}

void mcode_command_catalog_ensure(mcode_command_catalog *cat, const mcode_cli_status *clis,
                                  app_agent_kind agent, const char *workdir) {
    if (!cat || !clis || agent < 0 || agent >= APP_AGENT_COUNT) return;
    if (!clis->available[agent] || !clis->resolved_path[agent][0]) return;

    char norm_wd[MCODE_PATH_MAX] = "";
    if (workdir && workdir[0]) mcode_normalize_path(norm_wd, sizeof norm_wd, workdir);
    if (cat->fetch[agent]) {
        if (strcmp(cat->fetch[agent]->cwd, norm_wd) == 0) return;
    } else if (cat->launch_pending[agent]) {
        snprintf(cat->pending_cwd[agent], sizeof cat->pending_cwd[agent], "%s", norm_wd);
        return;
    }
    bool same_wd = (strcmp(cat->workdir[agent], norm_wd) == 0);
    if (same_wd && (cat->loaded[agent] || mcode_now_mono() < cat->retry_after[agent])) return;
    mcode_command_catalog_refresh(cat, clis, agent, norm_wd);
}

bool mcode_command_catalog_is_loading(const mcode_command_catalog *cat) {
    if (!cat) return false;
    for (int i = 0; i < APP_AGENT_COUNT; ++i) {
        if (cat->loading[i] || cat->launch_pending[i] || cat->fetch[i] != NULL) return true;
    }
    return false;
}

bool mcode_command_catalog_poll(mcode_command_catalog *cat, const mcode_cli_status *clis) {
    if (!cat) return false;
    bool updated = false;
    double now = mcode_now_mono();

    for (int i = 0; i < APP_AGENT_COUNT; ++i) {
        if (cat->launch_pending[i] && !cat->fetch[i] && now >= cat->launch_after_mono[i]) {
            cat->launch_pending[i] = false;
            if (!clis || !launch_cmd_fetch_now(cat, clis, (app_agent_kind)i, cat->pending_cwd[i])) {
                cat->loading[i] = false;
            }
            updated = true;
        }
        mcode_cmd_fetch *f = cat->fetch[i];
        if (!f) continue;

        mcode_mutex_lock(&f->mu);
        bool finished = f->finished;
        double opened_at = f->agy_session_opened_at;
        bool got_cmds = f->got_commands;
        mcode_mutex_unlock(&f->mu);

        if (!finished) {
            bool agy_quiet = (i == APP_AGENT_AGY && opened_at > 0.0 && !got_cmds && (now - opened_at) > 3.0);
            if (!f->timed_out && ((now - f->started_mono) > 18.0 || agy_quiet)) {
                f->timed_out = true;
                if (f->proc) { mcode_proc_close_stdin(f->proc); mcode_proc_stop(f->proc); }
            }
            continue;
        }

        cat->loading[i] = false;
        if (f->discard) {
            mcode_command_catalog_invalidate(cat, (app_agent_kind)i);
        } else if (f->got_commands) {
            mcode_command_catalog_set(cat, (app_agent_kind)i, f->cwd, f->cmds, f->cmd_count);
        } else {
            snprintf(cat->workdir[i], sizeof cat->workdir[i], "%s", f->cwd);
            cat->retry_after[i] = now + 10.0;
        }
        cmd_fetch_destroy(f);
        cat->fetch[i] = NULL;
        updated = true;
    }
    return updated;
}

void mcode_command_catalog_begin_shutdown(mcode_command_catalog *cat) {
    if (!cat) return;
    for (int i = 0; i < APP_AGENT_COUNT; ++i) {
        cat->launch_pending[i] = false;
        if (cat->fetch[i] && cat->fetch[i]->proc) mcode_proc_kill(cat->fetch[i]->proc);
    }
}

void mcode_command_catalog_free(mcode_command_catalog *cat) {
    if (!cat) return;
    for (int i = 0; i < APP_AGENT_COUNT; ++i) {
        cmd_fetch_destroy(cat->fetch[i]);
        free(cat->items[i]);
    }
    memset(cat, 0, sizeof *cat);
}

static bool resolve_codex_skill(const mcode_command_catalog *commands, const char *prompt,
                                char *name_out, size_t name_cap,
                                char *path_out, size_t path_cap,
                                const char **rest_args_out) {
    if (name_out && name_cap) name_out[0] = '\0';
    if (path_out && path_cap) path_out[0] = '\0';
    if (rest_args_out) *rest_args_out = "";
    if (!commands || !prompt) return false;
    char tok[MCODE_CMD_NAME_MAX];
    const char *rest = "";
    if (!split_leading_slash_cmd(prompt, tok, sizeof tok, &rest)) return false;
    const mcode_provider_cmd *items = commands->items[APP_AGENT_CODEX];
    for (int i = 0; i < commands->count[APP_AGENT_CODEX]; ++i) {
        if (!items[i].skill_path[0] || !str_eq_ci_local(items[i].cmd, tok)) continue;
        const char *bare = items[i].cmd[0] == '/' ? items[i].cmd + 1 : items[i].cmd;
        if (name_out && name_cap) snprintf(name_out, name_cap, "%s", bare);
        if (path_out && path_cap) snprintf(path_out, path_cap, "%s", items[i].skill_path);
        if (rest_args_out) *rest_args_out = rest;
        return true;
    }
    return false;
}

const char *mcode_agent_label(app_agent_kind kind) {
    switch (kind) {
    case APP_AGENT_CLAUDE: return "Claude Code";
    case APP_AGENT_CODEX:  return "Codex";
    case APP_AGENT_AGY:    return "Antigravity CLI";
    default:               return "Agent";
    }
}

const char *mcode_agent_short_label(app_agent_kind kind) {
    switch (kind) {
    case APP_AGENT_CLAUDE: return "Claude";
    case APP_AGENT_CODEX:  return "Codex";
    case APP_AGENT_AGY:    return "Agy";
    default:               return "AI";
    }
}

const char *mcode_agent_icon(app_agent_kind kind) {
    switch (kind) {
    case APP_AGENT_CLAUDE: return CUI_ICON_SPARKLES;
    case APP_AGENT_CODEX:  return CUI_ICON_TERMINAL;
    case APP_AGENT_AGY:    return CUI_ICON_ROCKET;
    default:               return CUI_ICON_CPU;
    }
}

static void parse_env_block(const char *block, char **out_items, int *count_p, int max_items) {
    if (!block || !block[0] || !out_items || !count_p) return;
    const char *p = block;
    while (*p && *count_p < max_items) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) --len;
        const char *s = p;
        while (len > 0 && (*s == ' ' || *s == '\t')) { ++s; --len; }
        if (len >= 3 && s[0] != '#') {
            const char *eq = memchr(s, '=', len);
            if (eq && eq > s) {
                /* Overwrite existing key if project overrides global */
                size_t klen = (size_t)(eq - s);
                char *entry = malloc(len + 1);
                if (entry) {
                    memcpy(entry, s, len);
                    entry[len] = '\0';
                    bool replaced = false;
                    for (int i = 0; i < *count_p; ++i) {
                        if (strncmp(out_items[i], s, klen) == 0 && out_items[i][klen] == '=') {
                            free(out_items[i]);
                            out_items[i] = entry;
                            replaced = true;
                            break;
                        }
                    }
                    if (!replaced) {
                        out_items[(*count_p)++] = entry;
                    }
                }
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
}

static void append_utf8_clamped(mcode_str *dst, const char *s, size_t max_bytes) {
    if (!dst || !s || !s[0] || max_bytes == 0) return;
    size_t len = strlen(s);
    if (len <= max_bytes) {
        mcode_str_append(dst, s, len);
        return;
    }
    static const char k_trunc[] = "... [truncated]";
    size_t keep = max_bytes > sizeof(k_trunc) ? (max_bytes - sizeof(k_trunc)) : 0;
    while (keep > 0 && ((unsigned char)s[keep] & 0xC0) == 0x80) --keep;
    if (keep > 0) mcode_str_append(dst, s, keep);
    mcode_str_append_cstr(dst, k_trunc);
}

static void format_prior_turn(const mcode_turn *tr, size_t max_turn_bytes, mcode_str *out) {
    mcode_str_clear(out);
    if (!tr) return;

    const char *prompt = mcode_str_cstr(&tr->prompt);
    bool has_prompt = (prompt && prompt[0]);
    bool has_body = false;
    for (int bi = 0; bi < tr->block_count; ++bi) {
        const mcode_block *b = &tr->blocks[bi];
        if ((b->kind == MCODE_BLOCK_TEXT || b->kind == MCODE_BLOCK_PLAN ||
             b->kind == MCODE_BLOCK_STEER || b->kind == MCODE_BLOCK_ERROR) &&
            mcode_str_cstr(&b->text)[0]) {
            has_body = true;
            break;
        }
        if (b->kind == MCODE_BLOCK_TOOL && (b->tool_name[0] || b->tool_detail[0])) {
            has_body = true;
            break;
        }
    }
    if (!has_prompt && !has_body) return;

    size_t text_cap = max_turn_bytes > 512 ? (max_turn_bytes / 2) : 256;
    if (has_prompt) {
        mcode_str_append_cstr(out, "User:\n");
        append_utf8_clamped(out, prompt, text_cap);
        mcode_str_append_cstr(out, "\n");
    }

    bool wrote_asst_hdr = false;
    int tools_shown = 0;
    int tools_omitted = 0;
    for (int bi = 0; bi < tr->block_count; ++bi) {
        const mcode_block *b = &tr->blocks[bi];
        if (b->kind == MCODE_BLOCK_TEXT || b->kind == MCODE_BLOCK_PLAN) {
            const char *txt = mcode_str_cstr(&b->text);
            if (!txt[0]) continue;
            if (!wrote_asst_hdr) {
                mcode_str_append_cstr(out, "Assistant:\n");
                wrote_asst_hdr = true;
            } else {
                mcode_str_append_cstr(out, "\n");
            }
            if (b->kind == MCODE_BLOCK_PLAN) mcode_str_append_cstr(out, "[Plan]\n");
            append_utf8_clamped(out, txt, text_cap);
            mcode_str_append_cstr(out, "\n");
        } else if (b->kind == MCODE_BLOCK_TOOL) {
            if (!b->tool_name[0] && !b->tool_detail[0]) continue;
            if (tools_shown < 8) {
                if (!wrote_asst_hdr) {
                    mcode_str_append_cstr(out, "Assistant:\n");
                    wrote_asst_hdr = true;
                }
                char tline[384];
                if (b->tool_detail[0]) {
                    snprintf(tline, sizeof tline, "[Tool: %s %s]\n",
                             b->tool_name[0] ? b->tool_name : "tool", b->tool_detail);
                } else {
                    snprintf(tline, sizeof tline, "[Tool: %s]\n", b->tool_name);
                }
                mcode_str_append_cstr(out, tline);
                ++tools_shown;
            } else {
                ++tools_omitted;
            }
        } else if (b->kind == MCODE_BLOCK_STEER) {
            const char *stxt = mcode_str_cstr(&b->text);
            if (!stxt[0]) continue;
            mcode_str_append_cstr(out, "User (steer):\n");
            append_utf8_clamped(out, stxt, text_cap / 2 > 128 ? text_cap / 2 : 128);
            mcode_str_append_cstr(out, "\n");
            wrote_asst_hdr = false;
        } else if (b->kind == MCODE_BLOCK_ERROR) {
            const char *etxt = mcode_str_cstr(&b->text);
            if (!etxt[0]) continue;
            if (!wrote_asst_hdr) {
                mcode_str_append_cstr(out, "Assistant:\n");
                wrote_asst_hdr = true;
            }
            mcode_str_append_cstr(out, "[Error: ");
            append_utf8_clamped(out, etxt, 512);
            mcode_str_append_cstr(out, "]\n");
        }
    }
    if (tools_omitted > 0) {
        char more[64];
        snprintf(more, sizeof more, "[... +%d more tools]\n", tools_omitted);
        mcode_str_append_cstr(out, more);
    }
}

/* shortcut: replays up to 24 KiB of prior transcript when native session fork/rewind is unavailable
 * (Claude partial fork/rewind, Antigravity ACP fork/rewind, or stale session fallback). */
bool mcode_agent_format_prior_context(const mcode_thread *thread, size_t max_bytes,
                                      mcode_str *out) {
    if (!out) return false;
    mcode_str_clear(out);
    if (!thread || thread->turn_count <= 0 || !thread->turns) return false;
    if (max_bytes == 0) max_bytes = 24576;

    static const char k_hdr[] =
        "[Prior Conversation Context]\n"
        "The following earlier turns happened in this thread before starting a fresh CLI session "
        "(for example after a fork or rewind). Continue seamlessly from this context.\n\n";
    static const char k_omitted[] = "[Earlier turns omitted]\n\n";
    static const char k_ftr[] = "[End Prior Conversation Context]";
    size_t overhead = sizeof(k_hdr) - 1 + sizeof(k_omitted) - 1 + sizeof(k_ftr) - 1;
    size_t body_budget = (max_bytes > overhead + 128) ? (max_bytes - overhead) : 128;

    int n = thread->turn_count;
    mcode_str *parts = calloc((size_t)n, sizeof *parts);
    if (!parts) return false;
    for (int i = 0; i < n; ++i) {
        mcode_str_init(&parts[i]);
        format_prior_turn(&thread->turns[i], body_budget, &parts[i]);
    }

    int last_nonempty = -1;
    for (int i = n - 1; i >= 0; --i) {
        if (parts[i].len > 0) { last_nonempty = i; break; }
    }
    if (last_nonempty < 0) {
        for (int i = 0; i < n; ++i) mcode_str_free(&parts[i]);
        free(parts);
        return false;
    }

    int first_keep = last_nonempty;
    size_t used = parts[last_nonempty].len;
    for (int i = last_nonempty - 1; i >= 0; --i) {
        if (parts[i].len == 0) continue;
        size_t need = parts[i].len + 1;
        if (used + need > body_budget) break;
        used += need;
        first_keep = i;
    }

    bool omitted = false;
    for (int i = 0; i < first_keep; ++i) {
        if (parts[i].len > 0) { omitted = true; break; }
    }

    mcode_str_append_cstr(out, k_hdr);
    if (omitted) mcode_str_append_cstr(out, k_omitted);
    bool wrote_any = false;
    for (int i = first_keep; i <= last_nonempty; ++i) {
        if (parts[i].len == 0) continue;
        if (wrote_any) mcode_str_append_cstr(out, "\n");
        if (i == last_nonempty && !wrote_any && parts[i].len > body_budget) {
            append_utf8_clamped(out, mcode_str_cstr(&parts[i]), body_budget);
            mcode_str_append_cstr(out, "\n");
        } else {
            mcode_str_append(out, parts[i].data, parts[i].len);
        }
        wrote_any = true;
    }
    mcode_str_append_cstr(out, k_ftr);

    for (int i = 0; i < n; ++i) mcode_str_free(&parts[i]);
    free(parts);
    return wrote_any;
}

static void agent_free_strv(char **v) {
    if (!v) return;
    for (size_t i = 0; v[i]; ++i) free(v[i]);
    free(v);
}

static char **agent_dup_strv(const char *const *v, int count) {
    if (!v || count <= 0) return NULL;
    char **out = calloc((size_t)count + 1, sizeof *out);
    if (!out) return NULL;
    for (int i = 0; i < count; ++i) {
        out[i] = strdup(v[i] ? v[i] : "");
        if (!out[i]) {
            agent_free_strv(out);
            return NULL;
        }
    }
    return out;
}

static void *agent_launch_thread_main(void *arg) {
    mcode_agent_run *run = (mcode_agent_run *)arg;
    if (!run) return NULL;

    /* Capture pre-turn Git tree checkpoint BEFORE spawning the agent so the
     * snapshot always reflects the clean pre-turn working tree. */
    if (run->launch_capture_ckpt && run->init_cwd[0]) {
        char ckpt[65] = "";
        if (mcode_git_capture_tree(run->init_cwd, ckpt, sizeof ckpt) && ckpt[0]) {
            mcode_mutex_lock(&run->mu);
            snprintf(run->captured_ckpt, sizeof run->captured_ckpt, "%s", ckpt);
            run->has_captured_ckpt = true;
            mcode_mutex_unlock(&run->mu);
        }
    }

    mcode_mutex_lock(&run->mu);
    bool cancelled = run->stop_requested || run->launch_cancel;
    bool emit_stopped = cancelled && !run->launch_cancel;
    if (cancelled) {
        run->launch_pending = false;
        mcode_mutex_unlock(&run->mu);
        if (emit_stopped) {
            agent_ev *ev = calloc(1, sizeof *ev);
            if (ev) {
                ev->kind = EV_DONE;
                ev->flag = true;
                push_ev(run, ev);
            }
        }
        mcode_mutex_lock(&run->mu);
        run->finished = true;
        mcode_mutex_unlock(&run->mu);
        return NULL;
    }

    /* Hold run->mu across mcode_proc_spawn so on_proc_bytes/on_proc_exit
     * always observe run->proc != NULL. */
    run->proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = (const char *const *)run->launch_argv,
        .cwd = run->init_cwd[0] ? run->init_cwd : NULL,
        .env = (run->launch_env && run->launch_env[0]) ? (const char *const *)run->launch_env : NULL,
        .merge_stderr = false,
        .open_stdin = true,
        .on_bytes = on_proc_bytes,
        .on_exit = on_proc_exit,
        .user = run,
    });
    mcode_proc *proc = run->proc;
    bool stop_now = run->stop_requested || run->launch_cancel;
    if (!proc) {
        run->launch_pending = false;
    }
    mcode_mutex_unlock(&run->mu);

    if (!proc) {
        char msg[MCODE_PATH_MAX + 32];
        snprintf(msg, sizeof msg, "Failed to spawn %s.",
                 (run->launch_bin && run->launch_bin[0]) ? run->launch_bin : "agent");
        emit_simple(run, EV_ERROR, msg);
        emit_simple(run, EV_STATUS, "Launch failed");
        agent_ev *ev = calloc(1, sizeof *ev);
        if (ev) {
            ev->kind = EV_DONE;
            ev->int_a = 1;
            push_ev(run, ev);
        }
        mcode_mutex_lock(&run->mu);
        run->finished = true;
        mcode_mutex_unlock(&run->mu);
        return NULL;
    }

    if (stop_now) {
        mcode_mutex_lock(&run->mu);
        run->launch_pending = false;
        mcode_mutex_unlock(&run->mu);
        mcode_proc_stop(proc);
        return NULL;
    }

    if (run->proto == AGENT_PROTO_CLAUDE_CTL) {
        char init_uuid[40] = "";
        mcode_mutex_lock(&run->mu);
        claude_make_uuid_locked(run, init_uuid);
        mcode_mutex_unlock(&run->mu);

        claude_ctl_send_user_msg(run, init_uuid, NULL,
                                 run->init_prompt ? run->init_prompt : "",
                                 (const char *const *)run->init_images.items,
                                 run->init_images.count);

        agent_steer_payload *queued = NULL;
        int qcount = 0;
        mcode_mutex_lock(&run->mu);
        run->rpc_prompt_sent = true;
        run->launch_pending = false;
        if (!run->stop_requested && !run->launch_cancel && !run->finished &&
            run->pending_live_steer_count > 0) {
            queued = run->pending_live_steers;
            qcount = run->pending_live_steer_count;
            run->pending_live_steers = NULL;
            run->pending_live_steer_count = 0;
            run->pending_live_steer_cap = 0;
        }
        mcode_mutex_unlock(&run->mu);

        for (int i = 0; i < qcount; ++i) {
            char suuid[40] = "";
            bool ok_reg = false;
            mcode_mutex_lock(&run->mu);
            if (!run->rpc_turn_done && !run->finished && !run->stop_requested) {
                if (run->claude_steer_count >= run->claude_steer_cap) {
                    int nc = run->claude_steer_cap ? run->claude_steer_cap * 2 : 4;
                    claude_live_steer *grown = realloc(run->claude_steers, (size_t)nc * sizeof *grown);
                    if (grown) {
                        run->claude_steers = grown;
                        run->claude_steer_cap = nc;
                    }
                }
                if (run->claude_steer_count < run->claude_steer_cap) {
                    char *dup = strdup(queued[i].text ? queued[i].text : "");
                    if (dup) {
                        claude_make_uuid_locked(run, suuid);
                        claude_live_steer *s = &run->claude_steers[run->claude_steer_count++];
                        snprintf(s->uuid, sizeof s->uuid, "%s", suuid);
                        s->text = dup;
                        mcode_image_list_init(&s->images);
                        if (queued[i].images.count > 0) {
                            mcode_image_list_copy(&s->images, &queued[i].images);
                        }
                        s->started = false;
                        s->completed = false;
                        ok_reg = true;
                    }
                }
            }
            mcode_mutex_unlock(&run->mu);
            if (ok_reg) {
                (void)claude_ctl_send_user_msg(run, suuid, "next",
                                               queued[i].text ? queued[i].text : "",
                                               (const char *const *)queued[i].images.items,
                                               queued[i].images.count);
            }
            steer_payload_free(&queued[i]);
        }
        free(queued);
    } else if (run->proto == AGENT_PROTO_CODEX_RPC) {
        mcode_mutex_lock(&run->mu);
        run->launch_pending = false;
        mcode_mutex_unlock(&run->mu);
        codex_rpc_send_initialize(run);
    } else if (run->proto == AGENT_PROTO_AGY_ACP) {
        agy_note_immediate_launch(mcode_now_mono());
        mcode_mutex_lock(&run->mu);
        run->launch_pending = false;
        mcode_mutex_unlock(&run->mu);
        agy_acp_send_initialize(run);
    } else {
        mcode_mutex_lock(&run->mu);
        run->launch_pending = false;
        mcode_mutex_unlock(&run->mu);
    }

    return NULL;
}

static mcode_agent_run *agent_start_internal(mcode_thread *thread, const app_settings *settings,
                                             const mcode_project *project,
                                             const mcode_command_catalog *commands,
                                             const char *prompt,
                                             const char *const *images, int image_count,
                                             bool async_launch, bool capture_git_checkpoint,
                                             char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    bool has_text = (prompt && prompt[0]);
    bool has_imgs = (images && image_count > 0);
    if (!thread || (!has_text && !has_imgs)) return NULL;
    if (!prompt) prompt = "";

    mcode_cli_status status;
    mcode_agent_detect_clis(settings, &status);
    if (!status.available[thread->agent]) {
        if (err && err_cap) {
            snprintf(err, err_cap, "%s CLI not found. Configure its path in Settings.",
                     mcode_agent_label(thread->agent));
        }
        return NULL;
    }

    /* Merge global + project custom instructions, env vars, and MCP config path */
    mcode_str merged_inst;
    mcode_str_init(&merged_inst);
    if (settings && settings->mcode.custom_instructions[0]) {
        mcode_str_append_cstr(&merged_inst, settings->mcode.custom_instructions);
    }
    if (project && project->custom_instructions[0]) {
        if (merged_inst.len > 0) mcode_str_append_cstr(&merged_inst, "\n\n");
        mcode_str_append_cstr(&merged_inst, project->custom_instructions);
    }

    char mcp_path_buf[MCODE_PATH_MAX] = "";
    const char *raw_mcp = "";
    if (project && project->mcp_config_path[0]) raw_mcp = project->mcp_config_path;
    else if (settings && settings->mcode.mcp_config_path[0]) raw_mcp = settings->mcode.mcp_config_path;
    if (raw_mcp[0]) expand_leading_tilde(raw_mcp, mcp_path_buf, sizeof mcp_path_buf);
    const char *mcp_path = mcp_path_buf;

    char *env_owned[90];
    int env_count = 0;
    if (settings && settings->mcode.env_vars[0]) {
        parse_env_block(settings->mcode.env_vars, env_owned, &env_count, 64);
    }
    if (project && project->env_vars[0]) {
        parse_env_block(project->env_vars, env_owned, &env_count, 64);
    }
    if (mcp_path[0] && env_count < 65) {
        size_t need = strlen(mcp_path) + 24;
        char *me = malloc(need);
        if (me) {
            snprintf(me, need, "MCODE_MCP_CONFIG=%s", mcp_path);
            env_owned[env_count++] = me;
        }
    }
    if (settings && settings->mcode.github_token[0]) {
        bool has_gh_tok_override = false;
        int base_cfg_count = -1;
        for (int i = 0; i < env_count; ++i) {
            if (strncmp(env_owned[i], "GITHUB_TOKEN=", 13) == 0) {
                has_gh_tok_override = true;
            } else if (strncmp(env_owned[i], "GIT_CONFIG_COUNT=", 17) == 0) {
                char *end = NULL;
                long v = strtol(env_owned[i] + 17, &end, 10);
                if (end && end > env_owned[i] + 17 && v >= 0 && v <= 1000) {
                    base_cfg_count = (int)v;
                }
            }
        }
        mcode_git_auth_env ga;
        if (mcode_git_auth_env_build(&ga, settings->mcode.github_token, base_cfg_count,
                                     true, false, !has_gh_tok_override)) {
            for (int i = 0; i < ga.count && env_count < 90; ++i) {
                env_owned[env_count++] = ga.owned[i];
                ga.owned[i] = NULL;
            }
            mcode_git_auth_env_free(&ga);
        }
    }
    const char *env_ptrs[91];
    for (int i = 0; i < env_count; ++i) env_ptrs[i] = env_owned[i];
    env_ptrs[env_count] = NULL;

    const char *bin = status.resolved_path[thread->agent];
    const char *model = mcode_agent_effective_model(thread, settings);
    enum { MAX_CODEX_MCP_OVERRIDES = 48 };
    char *codex_mcp_owned[MAX_CODEX_MCP_OVERRIDES];
    int codex_mcp_count = 0;
    const char *argv[40 + MAX_CODEX_MCP_OVERRIDES * 2];
    int n = 0;
    agent_proto_kind proto = AGENT_PROTO_CLAUDE_CTL;
    mcode_permission_mode perm_mode = thread->perm_mode;
    if (thread->auto_approve) perm_mode = MCODE_PERM_FULL_ACCESS;
    bool full_access = (perm_mode == MCODE_PERM_FULL_ACCESS);

    if (thread->agent == APP_AGENT_CLAUDE) {
        proto = AGENT_PROTO_CLAUDE_CTL;
        argv[n++] = bin;
        argv[n++] = "-p";
        argv[n++] = "--input-format";
        argv[n++] = "stream-json";
        argv[n++] = "--output-format";
        argv[n++] = "stream-json";
        argv[n++] = "--verbose";
        argv[n++] = "--include-partial-messages";
        argv[n++] = "--replay-user-messages";
        if (thread->session_id[0]) {
            argv[n++] = "--resume";
            argv[n++] = thread->session_id;
            if (thread->session_fork_pending) {
                argv[n++] = "--fork-session";
            }
        }
        if (model[0]) {
            argv[n++] = "--model";
            argv[n++] = model;
        }
        if (thread->reasoning_effort[0]) {
            argv[n++] = "--effort";
            argv[n++] = thread->reasoning_effort;
        }
        if (merged_inst.len > 0) {
            argv[n++] = "--append-system-prompt";
            argv[n++] = mcode_str_cstr(&merged_inst);
        }
        if (mcp_path[0]) {
            argv[n++] = "--mcp-config";
            argv[n++] = mcp_path;
        }
        /* Route AskUserQuestion (and permission prompts when not bypassed) over stdio control RPC. */
        argv[n++] = "--permission-prompt-tool";
        argv[n++] = "stdio";
        if (full_access) {
            argv[n++] = "--dangerously-skip-permissions";
        } else {
            argv[n++] = "--permission-prompts";
            argv[n++] = "host";
            if (perm_mode == MCODE_PERM_ACCEPT_EDITS) {
                argv[n++] = "--permission-mode";
                argv[n++] = "acceptEdits";
            } else if (perm_mode == MCODE_PERM_PLAN) {
                argv[n++] = "--permission-mode";
                argv[n++] = "plan";
            }
        }
    } else if (thread->agent == APP_AGENT_CODEX) {
        proto = AGENT_PROTO_CODEX_RPC;
        argv[n++] = bin;
        argv[n++] = "app-server";
        argv[n++] = "--listen";
        argv[n++] = "stdio://";
        if (mcp_path[0]) {
            size_t mlen = 0;
            char *mjson = read_text_file_bounded(mcp_path, 2 * 1024 * 1024, &mlen);
            if (mjson) {
                codex_mcp_count = mcode_agent_format_codex_mcp_overrides(
                    mjson, mlen, codex_mcp_owned, MAX_CODEX_MCP_OVERRIDES);
                free(mjson);
                for (int mi = 0; mi < codex_mcp_count; ++mi) {
                    argv[n++] = "-c";
                    argv[n++] = codex_mcp_owned[mi];
                }
            }
        }
    } else { /* APP_AGENT_AGY */
        proto = AGENT_PROTO_AGY_ACP;
        argv[n++] = bin;
        argv[n++] = "acp";
        argv[n++] = "--stdio";
        if (full_access) {
            argv[n++] = "--dangerously-skip-permissions";
        } else {
            argv[n++] = "--sandbox";
        }
    }
    argv[n] = NULL;

    /* Resolve Codex native RPC commands (/review, /compact, /goal, /shell, /mcp, /init)
     * and live skills (UserInput::Skill). */
    codex_rpc_action codex_action = CODEX_ACT_TURN;
    char *codex_action_arg = NULL;
    char codex_skill_name[MCODE_CMD_NAME_MAX] = "";
    char codex_skill_path[MCODE_PATH_MAX] = "";
    const char *wire_prompt = prompt;
    char codex_skill_fallback[MCODE_CMD_NAME_MAX + 4] = "";
    if (thread->agent == APP_AGENT_CODEX) {
        char scmd[MCODE_CMD_NAME_MAX];
        const char *sargs = "";
        if (split_leading_slash_cmd(prompt, scmd, sizeof scmd, &sargs)) {
            const char *a = sargs ? sargs : "";
            while (*a && isspace((unsigned char)*a)) ++a;
            size_t alen = strlen(a);
            while (alen > 0 && isspace((unsigned char)a[alen - 1])) --alen;

            if (str_eq_ci_local(scmd, "/review")) {
                codex_action = CODEX_ACT_REVIEW;
                if (alen > 0) codex_action_arg = dup_slice(a, alen);
            } else if (str_eq_ci_local(scmd, "/compact")) {
                codex_action = CODEX_ACT_COMPACT;
            } else if (str_eq_ci_local(scmd, "/goal")) {
                if (alen == 0) codex_action = CODEX_ACT_GOAL_GET;
                else if ((alen == 5 && ag_starts_with_icase(a, "clear")) ||
                         (alen == 3 && ag_starts_with_icase(a, "off")) ||
                         (alen == 4 && ag_starts_with_icase(a, "none"))) codex_action = CODEX_ACT_GOAL_CLEAR;
                else { codex_action = CODEX_ACT_GOAL_SET; codex_action_arg = dup_slice(a, alen); }
            } else if (str_eq_ci_local(scmd, "/shell")) {
                if (alen == 0) {
                    if (err && err_cap) snprintf(err, err_cap, "Usage: /shell <command>");
                    mcode_str_free(&merged_inst);
                    for (int i = 0; i < env_count; ++i) free(env_owned[i]);
                    for (int i = 0; i < codex_mcp_count; ++i) free(codex_mcp_owned[i]);
                    return NULL;
                }
                codex_action = CODEX_ACT_SHELL;
                codex_action_arg = dup_slice(a, alen);
            } else if (str_eq_ci_local(scmd, "/mcp")) {
                codex_action = CODEX_ACT_MCP_LIST;
            } else if (str_eq_ci_local(scmd, "/init")) {
                wire_prompt = "Generate a concise AGENTS.md at the repository root documenting "
                              "the codebase structure, build/test commands, and conventions for Codex.";
            } else if (commands) {
                const char *rest_args = "";
                if (resolve_codex_skill(commands, prompt, codex_skill_name, sizeof codex_skill_name,
                                        codex_skill_path, sizeof codex_skill_path, &rest_args)) {
                    if (rest_args && rest_args[0]) wire_prompt = rest_args;
                    else {
                        snprintf(codex_skill_fallback, sizeof codex_skill_fallback, "$%s", codex_skill_name);
                        wire_prompt = codex_skill_fallback;
                    }
                }
            }
        }
    }

    const char *p_trim = wire_prompt;
    while (*p_trim == ' ' || *p_trim == '\t') ++p_trim;
    bool agy_slash_cmd = (thread->agent == APP_AGENT_AGY && p_trim[0] == '/');

    /* Prepend custom instructions (Codex/AGY) and prior transcript context (fork/rewind
     * when starting a fresh CLI session) while keeping the raw prompt clean in the UI turn.
     * For AGY slash commands, keep the leading `/cmd` first so ACP recognizes it natively. */
    mcode_str effective_prompt;
    mcode_str_init(&effective_prompt);
    if (agy_slash_cmd) {
        mcode_str_append_cstr(&effective_prompt, p_trim);
        if (merged_inst.len > 0 && !thread->session_id[0]) {
            mcode_str_append_cstr(&effective_prompt, "\n\n[Custom Instructions]\n");
            mcode_str_append_cstr(&effective_prompt, mcode_str_cstr(&merged_inst));
        }
    } else {
        if (merged_inst.len > 0 && thread->agent != APP_AGENT_CLAUDE && !thread->session_id[0]) {
            mcode_str_append_cstr(&effective_prompt, "[Custom Instructions]\n");
            mcode_str_append_cstr(&effective_prompt, mcode_str_cstr(&merged_inst));
            mcode_str_append_cstr(&effective_prompt, "\n\n");
        }
        if (!thread->session_id[0] && thread->turn_count > 0) {
            mcode_str prior_ctx;
            mcode_str_init(&prior_ctx);
            if (mcode_agent_format_prior_context(thread, 24576, &prior_ctx) && prior_ctx.len > 0) {
                mcode_str_append(&effective_prompt, prior_ctx.data, prior_ctx.len);
                mcode_str_append_cstr(&effective_prompt, "\n\n[Current User Request]\n");
            }
            mcode_str_free(&prior_ctx);
        }
        mcode_str_append_cstr(&effective_prompt, wire_prompt);
    }

    /* Also prepare a fallback prompt (with prior context + custom instructions) when
     * resuming/forking/reverting an existing Codex/ACP session in case the provider rejects it. */
    mcode_str fallback_prompt;
    mcode_str_init(&fallback_prompt);
    if (!agy_slash_cmd && thread->session_id[0] && thread->agent != APP_AGENT_CLAUDE &&
        (thread->turn_count > 0 || merged_inst.len > 0)) {
        if (merged_inst.len > 0) {
            mcode_str_append_cstr(&fallback_prompt, "[Custom Instructions]\n");
            mcode_str_append_cstr(&fallback_prompt, mcode_str_cstr(&merged_inst));
            mcode_str_append_cstr(&fallback_prompt, "\n\n");
        }
        if (thread->turn_count > 0) {
            mcode_str prior_ctx;
            mcode_str_init(&prior_ctx);
            if (mcode_agent_format_prior_context(thread, 24576, &prior_ctx) && prior_ctx.len > 0) {
                mcode_str_append(&fallback_prompt, prior_ctx.data, prior_ctx.len);
                mcode_str_append_cstr(&fallback_prompt, "\n\n[Current User Request]\n");
            }
            mcode_str_free(&prior_ctx);
        }
        mcode_str_append_cstr(&fallback_prompt, wire_prompt);
    }

    mcode_agent_run *run = calloc(1, sizeof *run);
    if (!run) {
        free(codex_action_arg);
        mcode_str_free(&merged_inst);
        mcode_str_free(&effective_prompt);
        mcode_str_free(&fallback_prompt);
        for (int i = 0; i < env_count; ++i) free(env_owned[i]);
        for (int i = 0; i < codex_mcp_count; ++i) free(codex_mcp_owned[i]);
        return NULL;
    }
    run->agent = thread->agent;
    run->proto = proto;
    run->codex_action = codex_action;
    run->codex_action_arg = codex_action_arg;
    run->next_rpc_id = 100;
    run->init_prompt = dup_or_null(mcode_str_cstr(&effective_prompt));
    if (fallback_prompt.len > 0) {
        run->fallback_prompt = dup_or_null(mcode_str_cstr(&fallback_prompt));
    }
    if (codex_skill_name[0]) {
        snprintf(run->init_skill_name, sizeof run->init_skill_name, "%s", codex_skill_name);
        snprintf(run->init_skill_path, sizeof run->init_skill_path, "%s", codex_skill_path);
    }
    mcode_str_free(&effective_prompt);
    mcode_str_free(&fallback_prompt);
    mcode_image_list_init(&run->init_images);
    if (has_imgs) {
        mcode_image_list_append_from(&run->init_images, images, image_count);
    }
    if (thread->workdir[0]) snprintf(run->init_cwd, sizeof run->init_cwd, "%s", thread->workdir);
    if (mcp_path[0]) snprintf(run->init_mcp_path, sizeof run->init_mcp_path, "%s", mcp_path);
    if (model[0]) snprintf(run->init_model, sizeof run->init_model, "%s", model);
    if (thread->reasoning_effort[0]) {
        snprintf(run->init_effort, sizeof run->init_effort, "%s", thread->reasoning_effort);
    }
    run->init_speed = thread->speed_mode;
    run->init_perm_mode = perm_mode;
    if (thread->session_id[0]) {
        snprintf(run->init_session_id, sizeof run->init_session_id, "%s", thread->session_id);
        run->init_fork_session = thread->session_fork_pending;
        if (thread->fork_last_turn_id[0]) {
            snprintf(run->init_fork_last_turn_id, sizeof run->init_fork_last_turn_id,
                     "%s", thread->fork_last_turn_id);
        }
        if (thread->revert_before_turn_id[0]) {
            snprintf(run->init_revert_before_turn_id, sizeof run->init_revert_before_turn_id,
                     "%s", thread->revert_before_turn_id);
        }
    }
    mcode_str_init(&run->out_line);
    mcode_str_init(&run->err_line);
    mcode_str_init(&run->stderr_tail);
    mcode_mutex_init(&run->mu);
    mcode_cond_init(&run->write_cond);

    mcode_turn *turn = mcode_thread_add_turn(thread, prompt);
    if (!turn) {
        free(run->codex_action_arg);
        free(run->init_prompt);
        free(run->fallback_prompt);
        mcode_image_list_free(&run->init_images);
        mcode_cond_destroy(&run->write_cond);
        mcode_mutex_destroy(&run->mu);
        free(run);
        mcode_str_free(&merged_inst);
        for (int i = 0; i < env_count; ++i) free(env_owned[i]);
        for (int i = 0; i < codex_mcp_count; ++i) free(codex_mcp_owned[i]);
        return NULL;
    }
    if (run->init_images.count > 0) {
        mcode_image_list_copy(&turn->prompt_images, &run->init_images);
    }
    turn->running = true;
    turn->started_mono = mcode_now_mono();
    thread->run_started_mono = turn->started_mono;
    thread->updated_at = mcode_now_epoch();
    thread->scroll_to_bottom_frames = 2;
    thread->status_text[0] = '\0';
    memset(&thread->pending_approval, 0, sizeof thread->pending_approval);
    memset(&thread->pending_question, 0, sizeof thread->pending_question);

    if (async_launch) {
        run->launch_argv = agent_dup_strv(argv, n);
        run->launch_env = env_count > 0 ? agent_dup_strv(env_ptrs, env_count) : NULL;
        run->launch_bin = dup_or_null(bin);
        run->launch_capture_ckpt = capture_git_checkpoint;
        mcode_str_free(&merged_inst);
        for (int i = 0; i < env_count; ++i) free(env_owned[i]);
        for (int i = 0; i < codex_mcp_count; ++i) free(codex_mcp_owned[i]);

        if (!run->launch_argv || (env_count > 0 && !run->launch_env)) {
            turn->running = false;
            turn->failed = true;
            snprintf(thread->status_text, sizeof thread->status_text, "Launch failed");
            if (err && err_cap) snprintf(err, err_cap, "Out of memory starting %s.", bin);
            agent_free_strv(run->launch_argv);
            agent_free_strv(run->launch_env);
            free(run->launch_bin);
            free(run->codex_action_arg);
            free(run->init_prompt);
            free(run->fallback_prompt);
            mcode_image_list_free(&run->init_images);
            mcode_cond_destroy(&run->write_cond);
            mcode_mutex_destroy(&run->mu);
            free(run);
            return NULL;
        }

        mcode_mutex_lock(&run->mu);
        run->launch_pending = true;
        mcode_mutex_unlock(&run->mu);

        if (!mcode_thread_create(&run->launch_thread, agent_launch_thread_main, run)) {
            turn->running = false;
            turn->failed = true;
            snprintf(thread->status_text, sizeof thread->status_text, "Launch failed");
            if (err && err_cap) snprintf(err, err_cap, "Failed to start launch thread for %s.", bin);
            agent_free_strv(run->launch_argv);
            agent_free_strv(run->launch_env);
            free(run->launch_bin);
            free(run->codex_action_arg);
            free(run->init_prompt);
            free(run->fallback_prompt);
            mcode_image_list_free(&run->init_images);
            mcode_cond_destroy(&run->write_cond);
            mcode_mutex_destroy(&run->mu);
            free(run);
            return NULL;
        }
        run->launch_started = true;
        thread->active_run = run;
        app_log_info("Started %s turn in %s", mcode_agent_label(thread->agent), thread->workdir);
        return run;
    }

    mcode_mutex_lock(&run->mu);
    run->proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = argv,
        .cwd = thread->workdir[0] ? thread->workdir : NULL,
        .env = env_count > 0 ? env_ptrs : NULL,
        .merge_stderr = false,
        .open_stdin = true,
        .on_bytes = on_proc_bytes,
        .on_exit = on_proc_exit,
        .user = run,
    });
    mcode_mutex_unlock(&run->mu);
    mcode_str_free(&merged_inst);
    for (int i = 0; i < env_count; ++i) free(env_owned[i]);
    for (int i = 0; i < codex_mcp_count; ++i) free(codex_mcp_owned[i]);

    if (!run->proc) {
        turn->running = false;
        turn->failed = true;
        snprintf(thread->status_text, sizeof thread->status_text, "Launch failed");
        if (err && err_cap) snprintf(err, err_cap, "Failed to spawn %s.", bin);
        free(run->codex_action_arg);
        free(run->init_prompt);
        free(run->fallback_prompt);
        mcode_image_list_free(&run->init_images);
        mcode_cond_destroy(&run->write_cond);
        mcode_mutex_destroy(&run->mu);
        free(run);
        return NULL;
    }

    if (proto == AGENT_PROTO_CLAUDE_CTL) {
        char init_uuid[40] = "";
        mcode_mutex_lock(&run->mu);
        claude_make_uuid_locked(run, init_uuid);
        run->rpc_prompt_sent = true;
        mcode_mutex_unlock(&run->mu);
        claude_ctl_send_user_msg(run, init_uuid, NULL,
                                 run->init_prompt ? run->init_prompt : prompt,
                                 (const char *const *)run->init_images.items,
                                 run->init_images.count);
    } else if (proto == AGENT_PROTO_CODEX_RPC) {
        codex_rpc_send_initialize(run);
    } else if (proto == AGENT_PROTO_AGY_ACP) {
        agy_note_immediate_launch(mcode_now_mono());
        agy_acp_send_initialize(run);
    }

    thread->active_run = run;
    app_log_info("Started %s turn in %s", mcode_agent_label(thread->agent), thread->workdir);
    return run;
}

mcode_agent_run *mcode_agent_start_ex(mcode_thread *thread, const app_settings *settings,
                                      const mcode_project *project,
                                      const mcode_command_catalog *commands,
                                      const char *prompt,
                                      const char *const *images, int image_count,
                                      char *err, size_t err_cap) {
    return agent_start_internal(thread, settings, project, commands, prompt,
                                images, image_count, false, false, err, err_cap);
}

mcode_agent_run *mcode_agent_start_async(mcode_thread *thread, const app_settings *settings,
                                         const mcode_project *project,
                                         const mcode_command_catalog *commands,
                                         const char *prompt,
                                         const char *const *images, int image_count,
                                         bool capture_git_checkpoint,
                                         char *err, size_t err_cap) {
    return agent_start_internal(thread, settings, project, commands, prompt,
                                images, image_count, true, capture_git_checkpoint, err, err_cap);
}

static bool claude_ctl_send_interrupt(mcode_agent_run *run) {
    if (!run || !run->proc) return false;
    int64_t rpc_id = 0;
    mcode_mutex_lock(&run->mu);
    if (run->next_rpc_id < 100) run->next_rpc_id = 100;
    rpc_id = run->next_rpc_id++;
    mcode_mutex_unlock(&run->mu);

    char req_id[48];
    snprintf(req_id, sizeof req_id, "int_%lld", (long long)rpc_id);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "control_request");
    yyjson_mut_obj_add_strcpy(doc, root, "request_id", req_id);
    yyjson_mut_val *req = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, req, "subtype", "interrupt");
    yyjson_mut_obj_add_val(doc, root, "request", req);
    bool ok = send_json_doc_run(run, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_agent_poll(mcode_agent_run *run, mcode_thread *thread,
                      mcode_usage_tracker *usage, mcode_command_catalog *commands,
                      bool *out_finished) {
    if (out_finished) *out_finished = false;
    if (!run || !thread || thread->turn_count == 0) return false;

    bool escalate_stop = false;
    bool close_claude_stdin = false;
    char ckpt_copy[65] = "";
    mcode_mutex_lock(&run->mu);
    if (run->has_captured_ckpt) {
        snprintf(ckpt_copy, sizeof ckpt_copy, "%s", run->captured_ckpt);
        run->has_captured_ckpt = false;
    }
    agent_ev *list = run->head;
    run->head = NULL;
    run->tail = NULL;
    bool finished = run->finished;
    mcode_proc *proc = run->proc;
    if (!finished && run->interrupt_requested_at > 0.0 &&
        (mcode_now_mono() - run->interrupt_requested_at) > 2.5) {
        run->interrupt_requested_at = -1.0;
        escalate_stop = true;
    }
    if (!finished && run->proto == AGENT_PROTO_CLAUDE_CTL &&
        run->claude_waiting_steer_at > 0.0 &&
        (mcode_now_mono() - run->claude_waiting_steer_at) > 3.0) {
        run->claude_waiting_steer_at = -1.0;
        close_claude_stdin = true;
    }
    mcode_mutex_unlock(&run->mu);

    if (escalate_stop && proc) {
        mcode_proc_stop(proc);
    } else if (close_claude_stdin && proc) {
        mcode_proc_close_stdin(proc);
    }

    bool changed = false;
    mcode_turn *turn = &thread->turns[thread->turn_count - 1];
    if (ckpt_copy[0] && !turn->checkpoint_tree[0]) {
        snprintf(turn->checkpoint_tree, sizeof turn->checkpoint_tree, "%s", ckpt_copy);
        changed = true;
    }
    while (list) {
        agent_ev *next = list->next;
        apply_event(thread, turn, usage, commands, list);
        ev_free(list);
        list = next;
        changed = true;
    }
    if (turn->running) {
        turn->duration_sec = (float)(mcode_now_mono() - turn->started_mono);
    }
    if (changed || finished) {
        thread->turns_dirty = true;
    }
    if (finished && out_finished) *out_finished = true;
    return changed || finished;
}

void mcode_agent_stop(mcode_agent_run *run) {
    if (!run) return;
    mcode_mutex_lock(&run->mu);
    run->stop_requested = true;
    mcode_proc *proc = run->proc;
    mcode_mutex_unlock(&run->mu);
    if (!proc) return;
    if (run->proto == AGENT_PROTO_CODEX_RPC) {
        codex_rpc_send_turn_interrupt(run);
    } else if (run->proto == AGENT_PROTO_CLAUDE_CTL) {
        claude_ctl_send_interrupt(run);
    } else if (run->proto == AGENT_PROTO_AGY_ACP) {
        agy_acp_send_cancel(run);
    }
    mcode_proc_stop(proc);
}

bool mcode_agent_supports_live_steer(const mcode_agent_run *run) {
    return run != NULL &&
           (run->proto == AGENT_PROTO_CODEX_RPC ||
            run->proto == AGENT_PROTO_AGY_ACP ||
            run->proto == AGENT_PROTO_CLAUDE_CTL);
}

static bool buffer_live_steer_locked(mcode_agent_run *run, const char *message,
                                     const char *raw_message,
                                     const char *const *images, int image_count,
                                     const char *skill_name, const char *skill_path) {
    if (run->pending_live_steer_count >= run->pending_live_steer_cap) {
        int nc = run->pending_live_steer_cap ? run->pending_live_steer_cap * 2 : 4;
        agent_steer_payload *grown = realloc(run->pending_live_steers, (size_t)nc * sizeof *grown);
        if (!grown) return false;
        run->pending_live_steers = grown;
        run->pending_live_steer_cap = nc;
    }
    char *dup = strdup(message ? message : "");
    if (!dup) return false;
    char *raw_dup = (raw_message && raw_message[0]) ? strdup(raw_message) : NULL;
    agent_steer_payload *sp = &run->pending_live_steers[run->pending_live_steer_count++];
    memset(sp, 0, sizeof *sp);
    sp->text = dup;
    sp->raw_text = raw_dup;
    if (skill_name && skill_name[0]) snprintf(sp->skill_name, sizeof sp->skill_name, "%s", skill_name);
    if (skill_path && skill_path[0]) snprintf(sp->skill_path, sizeof sp->skill_path, "%s", skill_path);
    mcode_image_list_init(&sp->images);
    if (images && image_count > 0) mcode_image_list_append_from(&sp->images, images, image_count);
    return true;
}

mcode_steer_result mcode_agent_steer(mcode_agent_run *run, mcode_thread *thread,
                                     const mcode_command_catalog *commands,
                                     const char *message,
                                     const char *const *images, int image_count) {
    bool has_text = (message && message[0]);
    bool has_imgs = (images && image_count > 0);
    if (!run || (!has_text && !has_imgs)) return MCODE_STEER_FAILED;
    if (!message) message = "";

    bool has_approval = false;
    bool has_question = false;
    bool already_done = false;
    bool has_proc_or_launching = false;
    mcode_mutex_lock(&run->mu);
    has_proc_or_launching = (run->proc != NULL || run->launch_pending);
    has_approval = (run->approval_head != NULL);
    has_question = run->question_pending;
    already_done = run->rpc_turn_done || run->finished;
    mcode_mutex_unlock(&run->mu);

    if (!has_proc_or_launching) return MCODE_STEER_FAILED;

    if (already_done) {
        return MCODE_STEER_INTERRUPTING;
    }

    /* If interactive permission or question prompts are blocking the agent, clear all of them
     * first to unblock the RPC channel and redirect on the next turn. */
    if (has_approval || has_question) {
        for (int n = 0; n < 64 && has_approval; ++n) {
            mcode_agent_respond_approval(run, thread, MCODE_APPROVAL_DENY);
            mcode_mutex_lock(&run->mu);
            has_approval = (run->approval_head != NULL);
            mcode_mutex_unlock(&run->mu);
        }
        emit_simple(run, EV_APPROVAL_CLEAR, NULL);
        if (has_question) mcode_agent_respond_question(run, thread, false);
        mcode_mutex_lock(&run->mu);
        run->steer_interrupting = true;
        run->interrupt_requested_at = mcode_now_mono();
        mcode_mutex_unlock(&run->mu);
        if (run->proto == AGENT_PROTO_CLAUDE_CTL) {
            claude_ctl_send_interrupt(run);
        } else if (run->proto == AGENT_PROTO_AGY_ACP) {
            agy_acp_send_cancel(run);
        } else if (run->proto == AGENT_PROTO_CODEX_RPC) {
            codex_rpc_send_turn_interrupt(run);
        }
        return MCODE_STEER_INTERRUPTING;
    }

    if (run->proto == AGENT_PROTO_CODEX_RPC) {
        char sid[MCODE_SESSION_MAX] = "";
        char tid[128] = "";
        bool buffered = false, buf_oom = false;
        char sk_name[MCODE_CMD_NAME_MAX] = "";
        char sk_path[MCODE_PATH_MAX] = "";
        const char *wire_msg = message;
        char sk_fallback[MCODE_CMD_NAME_MAX + 4] = "";
        if (commands) {
            const char *rest_args = "";
            if (resolve_codex_skill(commands, message, sk_name, sizeof sk_name,
                                    sk_path, sizeof sk_path, &rest_args)) {
                if (rest_args && rest_args[0]) wire_msg = rest_args;
                else {
                    snprintf(sk_fallback, sizeof sk_fallback, "$%s", sk_name);
                    wire_msg = sk_fallback;
                }
            }
        }

        mcode_mutex_lock(&run->mu);
        if (run->rpc_turn_done || run->finished) {
            mcode_mutex_unlock(&run->mu);
            return MCODE_STEER_INTERRUPTING;
        }
        snprintf(sid, sizeof sid, "%s", run->active_session_id);
        snprintf(tid, sizeof tid, "%s", run->active_turn_id);
        if (!tid[0]) {
            if (buffer_live_steer_locked(run, wire_msg, message, images, image_count, sk_name, sk_path)) buffered = true;
            else buf_oom = true;
        }
        mcode_mutex_unlock(&run->mu);

        if (buffered) return MCODE_STEER_INJECTED;
        if (buf_oom) return MCODE_STEER_FAILED;
        bool already_flushed = false;
        if (codex_rpc_send_turn_steer(run, sid, tid, wire_msg, message, images, image_count,
                                      sk_name, sk_path, &already_flushed)) {
            return MCODE_STEER_INJECTED;
        }
        /* If flush_unsent_live_steers already emitted EV_STEER_REJECTED, don't duplicate. */
        if (already_flushed) return MCODE_STEER_INJECTED;
        return MCODE_STEER_INTERRUPTING;
    }

    if (run->proto == AGENT_PROTO_CLAUDE_CTL) {
        char steer_uuid[40] = "";
        bool buffered = false;
        bool oom = false;

        mcode_mutex_lock(&run->mu);
        if (run->rpc_turn_done || run->finished) {
            mcode_mutex_unlock(&run->mu);
            return MCODE_STEER_INTERRUPTING;
        }
        if (!run->rpc_prompt_sent && run->launch_pending) {
            if (buffer_live_steer_locked(run, message, NULL, images, image_count, NULL, NULL)) {
                buffered = true;
            } else {
                oom = true;
            }
            mcode_mutex_unlock(&run->mu);
            if (buffered) return MCODE_STEER_INJECTED;
            return MCODE_STEER_FAILED;
        }
        if (run->claude_steer_count >= run->claude_steer_cap) {
            int nc = run->claude_steer_cap ? run->claude_steer_cap * 2 : 4;
            claude_live_steer *grown = realloc(run->claude_steers, (size_t)nc * sizeof *grown);
            if (grown) {
                run->claude_steers = grown;
                run->claude_steer_cap = nc;
            } else {
                oom = true;
            }
        }
        if (!oom) {
            char *dup = strdup(message);
            if (dup) {
                claude_make_uuid_locked(run, steer_uuid);
                claude_live_steer *s = &run->claude_steers[run->claude_steer_count++];
                snprintf(s->uuid, sizeof s->uuid, "%s", steer_uuid);
                s->text = dup;
                mcode_image_list_init(&s->images);
                if (has_imgs) mcode_image_list_append_from(&s->images, images, image_count);
                s->started = false;
                s->completed = false;
            } else {
                oom = true;
            }
        }
        mcode_mutex_unlock(&run->mu);

        if (oom) return MCODE_STEER_FAILED;
        if (claude_ctl_send_user_msg(run, steer_uuid, "next", message, images, image_count)) {
            return MCODE_STEER_INJECTED;
        }
        bool removed = false;
        mcode_mutex_lock(&run->mu);
        for (int i = 0; i < run->claude_steer_count; ++i) {
            if (strcmp(run->claude_steers[i].uuid, steer_uuid) == 0) {
                free(run->claude_steers[i].text);
                mcode_image_list_free(&run->claude_steers[i].images);
                for (int j = i + 1; j < run->claude_steer_count; ++j) {
                    run->claude_steers[j - 1] = run->claude_steers[j];
                }
                run->claude_steer_count--;
                removed = true;
                break;
            }
        }
        mcode_mutex_unlock(&run->mu);
        if (!removed) return MCODE_STEER_INJECTED;
        return MCODE_STEER_INTERRUPTING;
    }

    if (run->proto == AGENT_PROTO_AGY_ACP) {
        bool prompt_sent = false;
        char sid[MCODE_SESSION_MAX] = "";
        bool buffered = false;
        bool buf_oom = false;

        mcode_mutex_lock(&run->mu);
        if (run->rpc_turn_done || run->finished) {
            mcode_mutex_unlock(&run->mu);
            return MCODE_STEER_INTERRUPTING;
        }
        prompt_sent = run->rpc_prompt_sent;
        snprintf(sid, sizeof sid, "%s", run->active_session_id);
        if (!prompt_sent || !sid[0]) {
            if (buffer_live_steer_locked(run, message, NULL, images, image_count, NULL, NULL)) buffered = true;
            else buf_oom = true;
        }
        mcode_mutex_unlock(&run->mu);

        if (buffered) return MCODE_STEER_INJECTED;
        if (buf_oom) return MCODE_STEER_FAILED;
        bool already_flushed = false;
        if (agy_acp_send_steer_prompt(run, sid, message, images, image_count, &already_flushed)) {
            return MCODE_STEER_INJECTED;
        }
        if (already_flushed) return MCODE_STEER_INJECTED;
        return MCODE_STEER_INTERRUPTING;
    }

    return MCODE_STEER_FAILED;
}

bool mcode_agent_respond_approval(mcode_agent_run *run, mcode_thread *thread,
                                  mcode_approval_decision decision) {
    if (thread) {
        memset(&thread->pending_approval, 0, sizeof thread->pending_approval);
    }
    if (!run || !run->proc || decision == MCODE_APPROVAL_NONE) return false;

    pending_approval_item *item = NULL;
    agent_ev *next_ev = NULL;

    mcode_mutex_lock(&run->mu);
    item = run->approval_head;
    if (item) {
        run->approval_head = item->next;
        if (!run->approval_head) run->approval_tail = NULL;
        item->next = NULL;
        if (run->approval_head) {
            next_ev = approval_make_ev(run->approval_head);
        }
    }
    mcode_mutex_unlock(&run->mu);

    if (!item) {
        ev_free(next_ev);
        return false;
    }

    approval_rpc_kind kind = item->kind;
    bool id_is_str = item->rpc_id_is_str;
    char id_str[128] = "";
    snprintf(id_str, sizeof id_str, "%s", item->rpc_id_str);
    int64_t id_num = item->rpc_id_num;
    char allow_opt[64] = "";
    snprintf(allow_opt, sizeof allow_opt, "%s", item->allow_opt);
    char allow_always_opt[64] = "";
    snprintf(allow_always_opt, sizeof allow_always_opt, "%s", item->allow_always_opt);
    char deny_opt[64] = "";
    snprintf(deny_opt, sizeof deny_opt, "%s", item->deny_opt);
    bool codex_amend = item->codex_use_amendment;
    char *payload = item->payload_json;
    item->payload_json = NULL;
    approval_item_free(item);

    bool ok = false;
    bool allow = (decision == MCODE_APPROVAL_ALLOW_ONCE || decision == MCODE_APPROVAL_ALLOW_SESSION);
    bool allow_sess = (decision == MCODE_APPROVAL_ALLOW_SESSION);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc) {
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);

        if (kind == APPROVAL_KIND_AGY_ACP) {
            const char *opt = deny_opt[0] ? deny_opt : "deny";
            if (allow_sess && allow_always_opt[0]) opt = allow_always_opt;
            else if (allow) opt = allow_opt[0] ? allow_opt : "allow";

            yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
            rpc_add_saved_id(doc, root, id_is_str, id_str, id_num);
            yyjson_mut_val *res = yyjson_mut_obj(doc);
            yyjson_mut_val *out = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, out, "outcome", "selected");
            yyjson_mut_obj_add_strcpy(doc, out, "optionId", opt);
            yyjson_mut_obj_add_val(doc, res, "outcome", out);
            yyjson_mut_obj_add_val(doc, root, "result", res);
            ok = send_json_doc_run(run, doc);
        } else if (kind == APPROVAL_KIND_CLAUDE_TOOL) {
            yyjson_mut_obj_add_str(doc, root, "type", "control_response");
            yyjson_mut_val *resp = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, resp, "subtype", "success");
            yyjson_mut_obj_add_strcpy(doc, resp, "request_id", id_str);
            yyjson_mut_val *inner = yyjson_mut_obj(doc);
            if (allow) {
                yyjson_mut_obj_add_str(doc, inner, "behavior", "allow");
                yyjson_mut_val *raw = yyjson_mut_rawcpy(doc, (payload && payload[0]) ? payload : "{}");
                if (raw) yyjson_mut_obj_add_val(doc, inner, "updatedInput", raw);
            } else {
                yyjson_mut_obj_add_str(doc, inner, "behavior", "deny");
                yyjson_mut_obj_add_str(doc, inner, "message", "User denied permission.");
            }
            yyjson_mut_obj_add_val(doc, resp, "response", inner);
            yyjson_mut_obj_add_val(doc, root, "response", resp);
            ok = send_json_doc_run(run, doc);
        } else if (kind == APPROVAL_KIND_CODEX_CMD) {
            yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
            rpc_add_saved_id(doc, root, id_is_str, id_str, id_num);
            yyjson_mut_val *res = yyjson_mut_obj(doc);
            if (allow_sess && codex_amend && payload && payload[0]) {
                yyjson_mut_val *raw = yyjson_mut_rawcpy(doc, payload);
                if (raw) yyjson_mut_obj_add_val(doc, res, "decision", raw);
                else yyjson_mut_obj_add_str(doc, res, "decision", "accept");
            } else if (allow_sess) {
                yyjson_mut_obj_add_str(doc, res, "decision", "acceptForSession");
            } else if (allow) {
                yyjson_mut_obj_add_str(doc, res, "decision", "accept");
            } else {
                yyjson_mut_obj_add_str(doc, res, "decision", "decline");
            }
            yyjson_mut_obj_add_val(doc, root, "result", res);
            ok = send_json_doc_run(run, doc);
        } else if (kind == APPROVAL_KIND_CODEX_FILE) {
            yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
            rpc_add_saved_id(doc, root, id_is_str, id_str, id_num);
            yyjson_mut_val *res = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, res, "decision",
                                   allow_sess ? "acceptForSession"
                                              : (allow ? "accept" : "decline"));
            yyjson_mut_obj_add_val(doc, root, "result", res);
            ok = send_json_doc_run(run, doc);
        } else if (kind == APPROVAL_KIND_CODEX_PERMS) {
            yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
            rpc_add_saved_id(doc, root, id_is_str, id_str, id_num);
            yyjson_mut_val *res = yyjson_mut_obj(doc);
            if (allow && payload && payload[0]) {
                yyjson_mut_val *raw = yyjson_mut_rawcpy(doc, payload);
                if (raw) yyjson_mut_obj_add_val(doc, res, "permissions", raw);
                else yyjson_mut_obj_add_val(doc, res, "permissions", yyjson_mut_obj(doc));
            } else {
                yyjson_mut_obj_add_val(doc, res, "permissions", yyjson_mut_obj(doc));
            }
            yyjson_mut_obj_add_str(doc, res, "scope", allow_sess ? "session" : "turn");
            yyjson_mut_obj_add_val(doc, root, "result", res);
            ok = send_json_doc_run(run, doc);
        } else if (kind == APPROVAL_KIND_CODEX_LEGACY) {
            yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
            rpc_add_saved_id(doc, root, id_is_str, id_str, id_num);
            yyjson_mut_val *res = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, res, "decision",
                                   allow_sess ? "approved_for_session"
                                              : (allow ? "approved" : "denied"));
            yyjson_mut_obj_add_val(doc, root, "result", res);
            ok = send_json_doc_run(run, doc);
        } else if (kind == APPROVAL_KIND_CODEX_ELICIT) {
            yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
            rpc_add_saved_id(doc, root, id_is_str, id_str, id_num);
            yyjson_mut_val *res = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, res, "action", allow ? "accept" : "decline");
            yyjson_mut_obj_add_val(doc, root, "result", res);
            ok = send_json_doc_run(run, doc);
        }

        yyjson_mut_doc_free(doc);
    }

    free(payload);
    if (next_ev) {
        push_ev(run, next_ev);
        if (thread) {
            snprintf(thread->status_text, sizeof thread->status_text, "Waiting for approval...");
        }
    } else if (ok && thread) {
        snprintf(thread->status_text, sizeof thread->status_text, "%s",
                 allow ? "Approved — continuing..." : "Denied — continuing...");
    }
    return ok;
}

bool mcode_question_format_answers(const mcode_pending_question *pq, mcode_str *out) {
    if (!pq || !out || pq->count <= 0) return false;
    mcode_str_clear(out);
    mcode_str ans;
    mcode_str_init(&ans);

    for (int i = 0; i < pq->count; ++i) {
        const mcode_question_item *qi = &pq->items[i];
        mcode_str_clear(&ans);
        for (int oi = 0; oi < qi->option_count; ++oi) {
            if (qi->selected_mask & (1u << oi)) {
                if (ans.len > 0) mcode_str_append_cstr(&ans, ", ");
                mcode_str_append_cstr(&ans, qi->options[oi].label);
            }
        }
        const char *ot = qi->other_text;
        while (*ot == ' ' || *ot == '\t' || *ot == '\r' || *ot == '\n') ++ot;
        if (ot[0]) {
            size_t olen = strlen(ot);
            while (olen > 0 && (ot[olen - 1] == ' ' || ot[olen - 1] == '\t' ||
                                ot[olen - 1] == '\r' || ot[olen - 1] == '\n')) {
                --olen;
            }
            if (olen > 0) {
                if (ans.len > 0) mcode_str_append_cstr(&ans, ", ");
                mcode_str_append(&ans, ot, olen);
            }
        }
        if (ans.len == 0) continue;
        if (out->len > 0) mcode_str_append_cstr(out, "\n\n");
        if (pq->count > 1 && qi->question[0]) {
            mcode_str_append_cstr(out, qi->question);
            mcode_str_append_cstr(out, "\n");
        }
        mcode_str_append_cstr(out, mcode_str_cstr(&ans));
    }
    mcode_str_free(&ans);
    return out->len > 0;
}

bool mcode_agent_respond_question(mcode_agent_run *run, mcode_thread *thread, bool submit) {
    mcode_pending_question snap;
    memset(&snap, 0, sizeof snap);
    if (thread) {
        snap = thread->pending_question;
        memset(&thread->pending_question, 0, sizeof thread->pending_question);
    }
    if (!run || !run->proc) return false;

    bool pending = false;
    question_rpc_kind kind = QUESTION_KIND_NONE;
    bool id_is_str = false;
    char id_str[128] = "";
    int64_t id_num = 0;
    char *payload = NULL;

    mcode_mutex_lock(&run->mu);
    pending = run->question_pending;
    if (pending) {
        run->question_pending = false;
        kind = run->question_kind;
        id_is_str = run->question_rpc_id_is_str;
        snprintf(id_str, sizeof id_str, "%s", run->question_rpc_id_str);
        id_num = run->question_rpc_id_num;
        payload = run->question_payload_json;
        run->question_payload_json = NULL;
    }
    mcode_mutex_unlock(&run->mu);

    if (!pending) {
        free(payload);
        return false;
    }

    bool ok = false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc) {
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);

        if (kind == QUESTION_KIND_CODEX) {
            yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
            rpc_add_saved_id(doc, root, id_is_str, id_str, id_num);
            yyjson_mut_val *res = yyjson_mut_obj(doc);
            yyjson_mut_val *ans_map = yyjson_mut_obj(doc);
            if (submit) {
                for (int i = 0; i < snap.count; ++i) {
                    const mcode_question_item *qi = &snap.items[i];
                    yyjson_mut_val *entry = yyjson_mut_obj(doc);
                    yyjson_mut_val *arr = yyjson_mut_arr(doc);
                    for (int oi = 0; oi < qi->option_count; ++oi) {
                        if (qi->selected_mask & (1u << oi)) {
                            yyjson_mut_arr_add_strcpy(doc, arr, qi->options[oi].label);
                        }
                    }
                    const char *ot = qi->other_text;
                    while (*ot == ' ' || *ot == '\t') ++ot;
                    if (ot[0]) {
                        yyjson_mut_arr_add_strcpy(doc, arr, ot);
                    }
                    yyjson_mut_obj_add_val(doc, entry, "answers", arr);
                    yyjson_mut_val *qk = yyjson_mut_strcpy(doc, qi->id[0] ? qi->id : "q");
                    if (qk) yyjson_mut_obj_put(ans_map, qk, entry);
                }
            }
            yyjson_mut_obj_add_val(doc, res, "answers", ans_map);
            yyjson_mut_obj_add_val(doc, root, "result", res);
            ok = send_json_doc_run(run, doc);
        } else if (kind == QUESTION_KIND_CLAUDE) {
            yyjson_mut_obj_add_str(doc, root, "type", "control_response");
            yyjson_mut_val *resp = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, resp, "subtype", "success");
            yyjson_mut_obj_add_strcpy(doc, resp, "request_id", id_str);
            yyjson_mut_val *inner = yyjson_mut_obj(doc);
            if (submit) {
                yyjson_mut_obj_add_str(doc, inner, "behavior", "allow");
                yyjson_mut_val *upd = yyjson_mut_obj(doc);
                /* Preserve original questions array from Claude's tool input */
                if (payload && payload[0]) {
                    yyjson_doc *pdoc = yyjson_read(payload, strlen(payload), 0);
                    if (pdoc) {
                        yyjson_val *proot = yyjson_doc_get_root(pdoc);
                        yyjson_val *qarr = yyjson_is_obj(proot) ? yyjson_obj_get(proot, "questions") : NULL;
                        if (qarr) {
                            yyjson_mut_val *qcopy = yyjson_val_mut_copy(doc, qarr);
                            if (qcopy) yyjson_mut_obj_add_val(doc, upd, "questions", qcopy);
                        }
                        yyjson_doc_free(pdoc);
                    }
                }
                yyjson_mut_val *ans_map = yyjson_mut_obj(doc);
                for (int i = 0; i < snap.count; ++i) {
                    const mcode_question_item *qi = &snap.items[i];
                    mcode_str joined;
                    mcode_str_init(&joined);
                    for (int oi = 0; oi < qi->option_count; ++oi) {
                        if (qi->selected_mask & (1u << oi)) {
                            if (joined.len > 0) mcode_str_append_cstr(&joined, ", ");
                            mcode_str_append_cstr(&joined, qi->options[oi].label);
                        }
                    }
                    const char *ot = qi->other_text;
                    while (*ot == ' ' || *ot == '\t') ++ot;
                    if (ot[0]) {
                        if (joined.len > 0) mcode_str_append_cstr(&joined, ", ");
                        mcode_str_append_cstr(&joined, ot);
                    }
                    yyjson_mut_val *k = yyjson_mut_strcpy(doc, qi->question);
                    yyjson_mut_val *v = yyjson_mut_strcpy(doc, mcode_str_cstr(&joined));
                    if (k && v) yyjson_mut_obj_put(ans_map, k, v);
                    mcode_str_free(&joined);
                }
                yyjson_mut_obj_add_val(doc, upd, "answers", ans_map);
                yyjson_mut_obj_add_val(doc, inner, "updatedInput", upd);
            } else {
                yyjson_mut_obj_add_str(doc, inner, "behavior", "deny");
                yyjson_mut_obj_add_str(doc, inner, "message", "User dismissed question.");
            }
            yyjson_mut_obj_add_val(doc, resp, "response", inner);
            yyjson_mut_obj_add_val(doc, root, "response", resp);
            ok = send_json_doc_run(run, doc);
        } else if (kind == QUESTION_KIND_AGY) {
            yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
            rpc_add_saved_id(doc, root, id_is_str, id_str, id_num);
            yyjson_mut_val *res = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_bool(doc, res, "cancelled", !submit);
            yyjson_mut_val *ans_map = yyjson_mut_obj(doc);
            mcode_str first_answer;
            mcode_str_init(&first_answer);
            if (submit) {
                for (int i = 0; i < snap.count; ++i) {
                    const mcode_question_item *qi = &snap.items[i];
                    yyjson_mut_val *arr = yyjson_mut_arr(doc);
                    mcode_str joined;
                    mcode_str_init(&joined);
                    for (int oi = 0; oi < qi->option_count; ++oi) {
                        if (qi->selected_mask & (1u << oi)) {
                            yyjson_mut_arr_add_strcpy(doc, arr, qi->options[oi].label);
                            if (joined.len > 0) mcode_str_append_cstr(&joined, ", ");
                            mcode_str_append_cstr(&joined, qi->options[oi].label);
                        }
                    }
                    const char *ot = qi->other_text;
                    while (*ot == ' ' || *ot == '\t') ++ot;
                    if (ot[0]) {
                        yyjson_mut_arr_add_strcpy(doc, arr, ot);
                        if (joined.len > 0) mcode_str_append_cstr(&joined, ", ");
                        mcode_str_append_cstr(&joined, ot);
                    }
                    if (i == 0 && joined.len > 0) {
                        mcode_str_set(&first_answer, mcode_str_cstr(&joined));
                    }
                    yyjson_mut_val *qk = yyjson_mut_strcpy(doc, qi->id[0] ? qi->id : qi->question);
                    if (qk) yyjson_mut_obj_put(ans_map, qk, arr);
                    mcode_str_free(&joined);
                }
            }
            yyjson_mut_obj_add_val(doc, res, "answers", ans_map);
            if (submit && first_answer.len > 0) {
                yyjson_mut_obj_add_strcpy(doc, res, "answer", mcode_str_cstr(&first_answer));
            }
            mcode_str_free(&first_answer);
            yyjson_mut_obj_add_val(doc, root, "result", res);
            ok = send_json_doc_run(run, doc);
        } else if (kind == QUESTION_KIND_AGY_ELICIT) {
            yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
            rpc_add_saved_id(doc, root, id_is_str, id_str, id_num);
            yyjson_mut_val *res = yyjson_mut_obj(doc);
            if (!submit) {
                yyjson_mut_obj_add_str(doc, res, "action", "cancel");
            } else {
                yyjson_mut_obj_add_str(doc, res, "action", "accept");
                yyjson_mut_val *content = yyjson_mut_obj(doc);
                for (int i = 0; i < snap.count; ++i) {
                    const mcode_question_item *qi = &snap.items[i];
                    const char *key = qi->id[0] ? qi->id : "q1";
                    const char *ot = qi->other_text;
                    while (*ot == ' ' || *ot == '\t') ++ot;
                    if (qi->multi_select) {
                        if (qi->selected_mask != 0 || (ot[0] && !qi->other_id[0])) {
                            yyjson_mut_val *arr = yyjson_mut_arr(doc);
                            for (int oi = 0; oi < qi->option_count; ++oi) {
                                if (qi->selected_mask & (1u << oi)) {
                                    const char *val = qi->options[oi].value[0]
                                        ? qi->options[oi].value : qi->options[oi].label;
                                    yyjson_mut_arr_add_strcpy(doc, arr, val);
                                }
                            }
                            if (ot[0] && !qi->other_id[0]) {
                                yyjson_mut_arr_add_strcpy(doc, arr, ot);
                            }
                            yyjson_mut_val *qk = yyjson_mut_strcpy(doc, key);
                            if (qk) yyjson_mut_obj_put(content, qk, arr);
                        }
                        if (ot[0] && qi->other_id[0]) {
                            yyjson_mut_val *ok_k = yyjson_mut_strcpy(doc, qi->other_id);
                            yyjson_mut_val *ok_v = yyjson_mut_strcpy(doc, ot);
                            if (ok_k && ok_v) yyjson_mut_obj_put(content, ok_k, ok_v);
                        }
                    } else if (qi->selected_mask != 0) {
                        for (int oi = 0; oi < qi->option_count; ++oi) {
                            if (qi->selected_mask & (1u << oi)) {
                                const char *val = qi->options[oi].value[0]
                                    ? qi->options[oi].value : qi->options[oi].label;
                                yyjson_mut_val *qk = yyjson_mut_strcpy(doc, key);
                                if (qk) {
                                    if (qi->value_kind == MCODE_QVAL_BOOL) {
                                        yyjson_mut_obj_put(content, qk,
                                            yyjson_mut_bool(doc, strcmp(val, "true") == 0));
                                    } else {
                                        yyjson_mut_val *qv = yyjson_mut_strcpy(doc, val);
                                        if (qv) yyjson_mut_obj_put(content, qk, qv);
                                    }
                                }
                                break;
                            }
                        }
                    } else if (ot[0]) {
                        const char *okey = qi->other_id[0] ? qi->other_id
                                         : (qi->option_count == 0 ? key : NULL);
                        if (okey) {
                            yyjson_mut_val *ok_k = yyjson_mut_strcpy(doc, okey);
                            if (ok_k) {
                                if (!qi->other_id[0] && qi->value_kind == MCODE_QVAL_INT) {
                                    char *end = NULL;
                                    long long iv = strtoll(ot, &end, 10);
                                    if (end && end != ot && *end == '\0') {
                                        yyjson_mut_obj_put(content, ok_k, yyjson_mut_sint(doc, (int64_t)iv));
                                    } else {
                                        yyjson_mut_obj_put(content, ok_k, yyjson_mut_strcpy(doc, ot));
                                    }
                                } else if (!qi->other_id[0] && qi->value_kind == MCODE_QVAL_NUMBER) {
                                    char *end = NULL;
                                    double dv = strtod(ot, &end);
                                    if (end && end != ot && *end == '\0' && isfinite(dv)) {
                                        yyjson_mut_obj_put(content, ok_k, yyjson_mut_real(doc, dv));
                                    } else {
                                        yyjson_mut_obj_put(content, ok_k, yyjson_mut_strcpy(doc, ot));
                                    }
                                } else {
                                    yyjson_mut_val *ok_v = yyjson_mut_strcpy(doc, ot);
                                    if (ok_v) yyjson_mut_obj_put(content, ok_k, ok_v);
                                }
                            }
                        }
                    }
                }
                yyjson_mut_obj_add_val(doc, res, "content", content);
            }
            yyjson_mut_obj_add_val(doc, root, "result", res);
            ok = send_json_doc_run(run, doc);
        }

        yyjson_mut_doc_free(doc);
    }

    free(payload);
    if (ok && thread) {
        snprintf(thread->status_text, sizeof thread->status_text, "%s",
                 submit ? "Answer sent — continuing..." : "Question dismissed — continuing...");
    }
    return ok;
}

void mcode_agent_destroy_timeout(mcode_agent_run *run, int grace_ms) {
    if (!run) return;
    /* Join any in-flight background launch thread before tearing down writer/proc. */
    mcode_mutex_lock(&run->mu);
    bool has_launcher = run->launch_started;
    run->launch_cancel = true;
    run->stop_requested = true;
    mcode_mutex_unlock(&run->mu);
    if (has_launcher) {
        mcode_thread_join(run->launch_thread);
        mcode_mutex_lock(&run->mu);
        run->launch_started = false;
        run->launch_pending = false;
        mcode_mutex_unlock(&run->mu);
    }
    /* Stop any async stdin writer before destroying run->proc so it never uses freed proc. */
    mcode_mutex_lock(&run->mu);
    bool has_writer = run->writer_started;
    run->writer_stop = true;
    mcode_cond_broadcast(&run->write_cond);
    mcode_mutex_unlock(&run->mu);
    if (has_writer) {
        if (run->proc && mcode_proc_is_running(run->proc)) {
            if (grace_ms > 0) {
                mcode_proc_stop(run->proc);
                double deadline = mcode_now_mono() + (double)grace_ms / 1000.0;
                while (mcode_proc_is_running(run->proc) && mcode_now_mono() < deadline) {
                    mcode_mutex_lock(&run->mu);
                    (void)mcode_cond_timedwait_ms(&run->write_cond, &run->mu, 10);
                    mcode_mutex_unlock(&run->mu);
                }
            }
            if (mcode_proc_is_running(run->proc)) {
                mcode_proc_kill(run->proc);
            }
        }
        mcode_thread_join(run->writer_thread);
        mcode_mutex_lock(&run->mu);
        run->writer_started = false;
        mcode_mutex_unlock(&run->mu);
    }
    if (run->proc) {
        mcode_proc_destroy_timeout(run->proc, grace_ms);
        run->proc = NULL;
    }
    mcode_mutex_lock(&run->mu);
    run_write_item *wi = run->write_head;
    run->write_head = run->write_tail = NULL;
    agent_ev *cur = run->head;
    run->head = run->tail = NULL;
    approval_queue_clear_locked(run);
    free(run->question_payload_json);
    run->question_payload_json = NULL;
    for (int i = 0; i < run->pending_live_steer_count; ++i) {
        steer_payload_free(&run->pending_live_steers[i]);
    }
    free(run->pending_live_steers);
    run->pending_live_steers = NULL;
    run->pending_live_steer_count = 0;
    run->pending_live_steer_cap = 0;
    for (int i = 0; i < run->inflight_steer_count; ++i) {
        steer_payload_free(&run->inflight_steers[i]);
    }
    run->inflight_steer_count = 0;
    for (int i = 0; i < run->claude_steer_count; ++i) {
        free(run->claude_steers[i].text);
        mcode_image_list_free(&run->claude_steers[i].images);
    }
    free(run->claude_steers);
    run->claude_steers = NULL;
    run->claude_steer_count = 0;
    run->claude_steer_cap = 0;
    mcode_mutex_unlock(&run->mu);
    while (wi) {
        run_write_item *wn = wi->next;
        free(wi->data);
        free(wi);
        wi = wn;
    }
    while (cur) {
        agent_ev *next = cur->next;
        ev_free(cur);
        cur = next;
    }
    agent_free_strv(run->launch_argv);
    agent_free_strv(run->launch_env);
    free(run->launch_bin);
    free(run->codex_action_arg);
    free(run->init_prompt);
    free(run->fallback_prompt);
    mcode_image_list_free(&run->init_images);
    mcode_str_free(&run->out_line);
    mcode_str_free(&run->err_line);
    mcode_str_free(&run->stderr_tail);
    mcode_cond_destroy(&run->write_cond);
    mcode_mutex_destroy(&run->mu);
    free(run);
}

void mcode_agent_destroy(mcode_agent_run *run) {
    mcode_agent_destroy_timeout(run, 150);
}

/* ---- Asynchronous thread title & commit message generation ---- */

typedef struct warm_one_shot_worker warm_one_shot_worker;

typedef struct {
    app_agent_kind agent;
    char *bin;
    char *model;
    char *effort;
    char *workdir;
    char *sys_prompt;
    char *prompt;
    char agy_timeout[16];
} one_shot_spec;

typedef struct {
    app_agent_kind agent;
    mcode_one_shot_pool *pool;
    warm_one_shot_worker *warm_worker;
    mcode_proc *proc;
    mcode_mutex mu;
    mcode_str stdout_buf;
    mcode_str stderr_buf;
    size_t scanned_stdout_len;
    double started_mono;
    double launch_after_mono;
    double timeout_s;
    bool timed_out;
    bool user_stopped;
    bool finished;
    bool killed;
    bool early_completed;
    bool from_warm;
    int exit_code;
    one_shot_spec pending;
    bool has_warm_cold_fallback;
    one_shot_spec warm_cold_fallback;
    bool has_fallback;
    one_shot_spec fallback;
} one_shot_run;

struct mcode_title_run {
    one_shot_run os;
};

struct mcode_commit_msg_run {
    one_shot_run os;
};

struct mcode_pr_desc_run {
    one_shot_run os;
};

bool mcode_agent_sanitize_title(const char *raw, char *out, size_t cap) {
    if (!out || cap < 2) return false;
    out[0] = '\0';
    if (!raw || !raw[0]) return false;

    /* Pick the first non-empty line, stripping ANSI codes and spinner \r segments. */
    char clean[512];
    clean[0] = '\0';
    const char *p = raw;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t line_len = nl ? (size_t)(nl - p) : strlen(p);
        while (line_len > 0 && p[line_len - 1] == '\r') --line_len;

        const char *seg = p;
        size_t seg_len = line_len;
        for (size_t i = 0; i < line_len; ++i) {
            if (p[i] == '\r') {
                seg = p + i + 1;
                seg_len = line_len - (i + 1);
            }
        }

        char tmp[512];
        strip_ansi_into(seg, seg_len, tmp, sizeof tmp);
        char *s = tmp;
        while (*s && isspace((unsigned char)*s)) ++s;
        if (*s) {
            snprintf(clean, sizeof clean, "%s", s);
            break;
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (!clean[0]) return false;

    char *s = clean;
    size_t slen = strlen(s);
    while (slen > 0 && isspace((unsigned char)s[slen - 1])) s[--slen] = '\0';

    /* Strip leading markdown headings/bullets and common "Title:" labels. */
    bool stripped = true;
    while (stripped && slen > 0) {
        stripped = false;
        while (slen > 0 && isspace((unsigned char)*s)) { ++s; --slen; stripped = true; }
        if (slen > 0 && *s == '#') {
            while (slen > 0 && *s == '#') { ++s; --slen; }
            while (slen > 0 && isspace((unsigned char)*s)) { ++s; --slen; }
            stripped = true;
        } else if (slen >= 2 && (*s == '-' || *s == '*') && isspace((unsigned char)s[1])) {
            s += 2;
            slen -= 2;
            stripped = true;
        }
        static const char *const k_labels[] = { "thread title:", "title:", "summary:" };
        for (size_t i = 0; i < sizeof k_labels / sizeof k_labels[0]; ++i) {
            size_t llen = strlen(k_labels[i]);
            if (slen > llen && ag_starts_with_icase(s, k_labels[i])) {
                s += llen;
                slen -= llen;
                stripped = true;
                break;
            }
        }
        while (slen > 0 && isspace((unsigned char)s[slen - 1])) { s[--slen] = '\0'; stripped = true; }

        /* Unwrap symmetric quotes, backticks, or markdown emphasis. */
        if (slen >= 4 && s[0] == '*' && s[1] == '*' && s[slen - 2] == '*' && s[slen - 1] == '*') {
            s += 2;
            slen -= 4;
            s[slen] = '\0';
            stripped = true;
        } else if (slen >= 2 &&
                   ((s[0] == '"' && s[slen - 1] == '"') ||
                    (s[0] == '\'' && s[slen - 1] == '\'') ||
                    (s[0] == '`' && s[slen - 1] == '`') ||
                    (s[0] == '*' && s[slen - 1] == '*') ||
                    (s[0] == '_' && s[slen - 1] == '_'))) {
            ++s;
            slen -= 2;
            s[slen] = '\0';
            stripped = true;
        }
    }

    /* Collapse internal whitespace and clamp to a sidebar-friendly length. */
    size_t max_len = cap - 1;
    if (max_len > 72) max_len = 72;
    size_t w = 0;
    bool prev_space = false;
    for (size_t i = 0; i < slen && w < max_len; ++i) {
        unsigned char ch = (unsigned char)s[i];
        if (isspace(ch)) {
            if (w == 0 || prev_space) continue;
            out[w++] = ' ';
            prev_space = true;
        } else if (ch < 0x20 || ch == 0x7f) {
            continue;
        } else {
            out[w++] = (char)ch;
            prev_space = false;
        }
    }
    /* Avoid splitting a multi-byte UTF-8 sequence at max_len. */
    if (w == max_len && w > 0) {
        size_t tail = w;
        while (tail > 0 && ((unsigned char)out[tail - 1] & 0xC0) == 0x80) --tail;
        if (tail > 0) {
            unsigned char lead = (unsigned char)out[tail - 1];
            size_t need = 1;
            if ((lead & 0xE0) == 0xC0) need = 2;
            else if ((lead & 0xF0) == 0xE0) need = 3;
            else if ((lead & 0xF8) == 0xF0) need = 4;
            if (w - (tail - 1) < need) w = tail - 1;
        }
    }

    /* Strip trailing punctuation and whitespace. */
    while (w > 0 && (isspace((unsigned char)out[w - 1]) ||
                     out[w - 1] == '.' || out[w - 1] == ':' ||
                     out[w - 1] == ';' || out[w - 1] == ',')) {
        --w;
    }
    out[w] = '\0';
    return w >= 2;
}

static void extract_content_text_blocks(yyjson_val *msg, mcode_str *dst) {
    if (!yyjson_is_obj(msg) || !dst) return;
    yyjson_val *content = yyjson_obj_get(msg, "content");
    if (!yyjson_is_arr(content)) return;
    size_t idx, max;
    yyjson_val *item;
    yyjson_arr_foreach(content, idx, max, item) {
        const char *it = jstr(item, "type");
        if (it && strcmp(it, "text") == 0) {
            const char *txt = jstr(item, "text");
            if (txt && txt[0]) mcode_str_append_cstr(dst, txt);
        }
    }
}

static bool extract_one_shot_response_text(app_agent_kind agent, const char *raw, size_t len,
                                           mcode_str *out_text) {
    if (!out_text) return false;
    mcode_str_clear(out_text);
    if (!raw || len == 0) return false;

    mcode_str extracted;
    mcode_str plain;
    mcode_str_init(&extracted);
    mcode_str_init(&plain);
    bool saw_json = false;
    bool saw_error = false;

    const char *p = raw;
    const char *end = raw + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t line_len = nl ? (size_t)(nl - p) : (size_t)(end - p);
        while (line_len > 0 && p[line_len - 1] == '\r') --line_len;

        const char *trim = p;
        size_t tlen = line_len;
        while (tlen > 0 && isspace((unsigned char)*trim)) { ++trim; --tlen; }
        while (tlen > 0 && isspace((unsigned char)trim[tlen - 1])) --tlen;

        bool handled_json = false;
        if (tlen >= 2 && trim[0] == '{') {
            yyjson_doc *doc = yyjson_read(trim, tlen, 0);
            if (doc) {
                yyjson_val *root = yyjson_doc_get_root(doc);
                if (yyjson_is_obj(root)) {
                    saw_json = true;
                    handled_json = true;

                    if (agent == APP_AGENT_CLAUDE) {
                        const char *type = jstr(root, "type");
                        if (type && strcmp(type, "result") == 0) {
                            yyjson_val *err_v = yyjson_obj_get(root, "is_error");
                            bool is_err = yyjson_is_bool(err_v) && yyjson_get_bool(err_v);
                            if (is_err) {
                                saw_error = true;
                                mcode_str_clear(&extracted);
                            } else {
                                const char *res = jstr(root, "result");
                                if (res && res[0]) mcode_str_set(&extracted, res);
                            }
                        } else if (type && strcmp(type, "stream_event") == 0) {
                            yyjson_val *ev = yyjson_obj_get(root, "event");
                            yyjson_val *delta = yyjson_is_obj(ev) ? yyjson_obj_get(ev, "delta") : NULL;
                            const char *dt = jstr(delta, "type");
                            if (dt && strcmp(dt, "text_delta") == 0) {
                                const char *txt = jstr(delta, "text");
                                if (txt && txt[0]) mcode_str_append_cstr(&extracted, txt);
                            }
                        } else if (type && strcmp(type, "assistant") == 0 && extracted.len == 0) {
                            extract_content_text_blocks(yyjson_obj_get(root, "message"), &extracted);
                        }
                    } else if (agent == APP_AGENT_CODEX) {
                        const char *type = jstr(root, "type");
                        if (type && (strcmp(type, "error") == 0 || strcmp(type, "turn.failed") == 0)) {
                            saw_error = true;
                        } else if (type && strcmp(type, "item.completed") == 0) {
                            yyjson_val *item = yyjson_obj_get(root, "item");
                            const char *itype = jstr(item, "type");
                            if (itype && (strcmp(itype, "agent_message") == 0 ||
                                          strcmp(itype, "message") == 0)) {
                                const char *txt = jstr(item, "text");
                                if (txt && txt[0]) mcode_str_set(&extracted, txt);
                            }
                        }
                    } else { /* APP_AGENT_AGY */
                        const char *event = jstr(root, "event");
                        const char *type = jstr(root, "type");
                        if (event && strcmp(event, "init") == 0) {
                            /* Ignore stream init envelope */
                        } else if (event && strcmp(event, "step_update") == 0) {
                            yyjson_val *su = yyjson_obj_get(root, "step_update");
                            const char *stype = jstr(su, "step_type");
                            if (stype && strcmp(stype, "agent_response") == 0) {
                                const char *td = jstr(su, "text_delta");
                                if (td && td[0]) mcode_str_append_cstr(&extracted, td);
                            }
                        } else if (event && strcmp(event, "result") == 0 &&
                                   yyjson_is_obj(yyjson_obj_get(root, "result"))) {
                            yyjson_val *res_obj = yyjson_obj_get(root, "result");
                            const char *status = jstr(res_obj, "status");
                            const char *err_s = jstr(res_obj, "error");
                            if ((err_s && err_s[0]) ||
                                (status && status[0] && strcmp(status, "SUCCESS") != 0)) {
                                saw_error = true;
                                mcode_str_clear(&extracted);
                            } else {
                                const char *resp = jstr(res_obj, "response");
                                if (resp && resp[0]) mcode_str_set(&extracted, resp);
                            }
                        } else if (!event && !type &&
                                   (yyjson_obj_get(root, "response") || yyjson_obj_get(root, "status"))) {
                            const char *status = jstr(root, "status");
                            const char *err_s = jstr(root, "error");
                            if ((err_s && err_s[0]) ||
                                (status && status[0] && strcmp(status, "SUCCESS") != 0)) {
                                saw_error = true;
                                mcode_str_clear(&extracted);
                            } else {
                                const char *resp = jstr(root, "response");
                                if (resp && resp[0]) mcode_str_set(&extracted, resp);
                            }
                        } else {
                            if (!type) type = event;
                            yyjson_val *err_v = yyjson_obj_get(root, "is_error");
                            bool is_err = yyjson_is_bool(err_v) && yyjson_get_bool(err_v);
                            if (is_err || (type && (strcmp(type, "error") == 0 || strcmp(type, "failed") == 0))) {
                                saw_error = true;
                            } else if (type && (strcmp(type, "thinking") == 0 ||
                                                strcmp(type, "reasoning") == 0 ||
                                                strcmp(type, "thought") == 0 ||
                                                strcmp(type, "tool_use") == 0 ||
                                                strcmp(type, "tool_call") == 0 ||
                                                strcmp(type, "function_call") == 0 ||
                                                strcmp(type, "tool_result") == 0 ||
                                                strcmp(type, "function_response") == 0 ||
                                                strcmp(type, "system") == 0)) {
                                /* Ignore non-text events */
                            } else {
                                const char *delta = jstr(root, "delta");
                                const char *txt = jstr(root, "text");
                                const char *content = jstr(root, "content");
                                const char *res = jstr(root, "result");
                                if (delta && delta[0]) {
                                    mcode_str_append_cstr(&extracted, delta);
                                } else if (txt && txt[0]) {
                                    mcode_str_append_cstr(&extracted, txt);
                                } else if (content && content[0]) {
                                    mcode_str_append_cstr(&extracted, content);
                                } else if (res && res[0] && extracted.len == 0) {
                                    mcode_str_set(&extracted, res);
                                } else if (extracted.len == 0) {
                                    extract_content_text_blocks(yyjson_obj_get(root, "message"), &extracted);
                                }
                            }
                        }
                    }
                }
                yyjson_doc_free(doc);
            }
        }

        if (!handled_json && !saw_json && tlen > 0) {
            if (plain.len > 0) mcode_str_append_cstr(&plain, "\n");
            mcode_str_append(&plain, trim, tlen);
        }

        if (!nl) break;
        p = nl + 1;
    }

    bool ok = false;
    if (saw_json) {
        if (extracted.len > 0 && !saw_error) {
            mcode_str_set(out_text, mcode_str_cstr(&extracted));
            ok = true;
        }
    } else if (plain.len > 0) {
        mcode_str_set(out_text, mcode_str_cstr(&plain));
        ok = true;
    }

    mcode_str_free(&extracted);
    mcode_str_free(&plain);
    return ok;
}

bool mcode_agent_parse_title_response(app_agent_kind agent, const char *raw, size_t len,
                                      char *out, size_t cap) {
    if (!out || cap < 2) return false;
    out[0] = '\0';
    mcode_str text;
    mcode_str_init(&text);
    bool ok = extract_one_shot_response_text(agent, raw, len, &text) &&
              mcode_agent_sanitize_title(mcode_str_cstr(&text), out, cap);
    mcode_str_free(&text);
    return ok;
}

bool mcode_agent_sanitize_commit_msg(const char *raw, char *out, size_t cap) {
    if (!out || cap < 2) return false;
    out[0] = '\0';
    if (!raw || !raw[0]) return false;

    static const char *const k_labels[] = {
        "suggested commit message:",
        "git commit message:",
        "commit message:",
        "message:",
        "subject:",
    };

    char clean[512];
    clean[0] = '\0';
    const char *p = raw;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t line_len = nl ? (size_t)(nl - p) : strlen(p);
        while (line_len > 0 && p[line_len - 1] == '\r') --line_len;

        const char *seg = p;
        size_t seg_len = line_len;
        for (size_t i = 0; i < line_len; ++i) {
            if (p[i] == '\r') {
                seg = p + i + 1;
                seg_len = line_len - (i + 1);
            }
        }

        char tmp[512];
        strip_ansi_into(seg, seg_len, tmp, sizeof tmp);
        char *s = tmp;
        while (*s && isspace((unsigned char)*s)) ++s;
        size_t sl = strlen(s);
        while (sl > 0 && isspace((unsigned char)s[sl - 1])) s[--sl] = '\0';

        /* Skip empty lines and markdown code-fence delimiters (``` or ~~~). */
        if (!*s || strncmp(s, "```", 3) == 0 || strncmp(s, "~~~", 3) == 0) {
            if (!nl) break;
            p = nl + 1;
            continue;
        }

        /* Skip standalone label lines like "Commit message:" with text on next line. */
        bool label_only = false;
        for (size_t i = 0; i < sizeof k_labels / sizeof k_labels[0]; ++i) {
            size_t llen = strlen(k_labels[i]);
            if (sl == llen && ag_starts_with_icase(s, k_labels[i])) {
                label_only = true;
                break;
            }
        }
        if (label_only) {
            if (!nl) break;
            p = nl + 1;
            continue;
        }

        snprintf(clean, sizeof clean, "%s", s);
        break;
    }
    if (!clean[0]) return false;

    char *s = clean;
    size_t slen = strlen(s);
    while (slen > 0 && isspace((unsigned char)s[slen - 1])) s[--slen] = '\0';

    bool stripped = true;
    while (stripped && slen > 0) {
        stripped = false;
        while (slen > 0 && isspace((unsigned char)*s)) { ++s; --slen; stripped = true; }
        if (slen > 0 && *s == '#') {
            while (slen > 0 && *s == '#') { ++s; --slen; }
            while (slen > 0 && isspace((unsigned char)*s)) { ++s; --slen; }
            stripped = true;
        } else if (slen >= 2 && (*s == '-' || *s == '*') && isspace((unsigned char)s[1])) {
            s += 2;
            slen -= 2;
            stripped = true;
        }
        for (size_t i = 0; i < sizeof k_labels / sizeof k_labels[0]; ++i) {
            size_t llen = strlen(k_labels[i]);
            if (slen > llen && ag_starts_with_icase(s, k_labels[i])) {
                s += llen;
                slen -= llen;
                stripped = true;
                break;
            }
        }
        while (slen > 0 && isspace((unsigned char)s[slen - 1])) { s[--slen] = '\0'; stripped = true; }

        if (slen >= 4 && s[0] == '*' && s[1] == '*' && s[slen - 2] == '*' && s[slen - 1] == '*') {
            s += 2;
            slen -= 4;
            s[slen] = '\0';
            stripped = true;
        } else if (slen >= 2 &&
                   ((s[0] == '"' && s[slen - 1] == '"') ||
                    (s[0] == '\'' && s[slen - 1] == '\'') ||
                    (s[0] == '`' && s[slen - 1] == '`') ||
                    (s[0] == '*' && s[slen - 1] == '*') ||
                    (s[0] == '_' && s[slen - 1] == '_'))) {
            ++s;
            slen -= 2;
            s[slen] = '\0';
            stripped = true;
        }
    }

    /* Collapse internal whitespace and clamp to a clean single-line commit subject. */
    size_t max_len = cap - 1;
    if (max_len > 140) max_len = 140;
    size_t w = 0;
    bool prev_space = false;
    for (size_t i = 0; i < slen && w < max_len; ++i) {
        unsigned char ch = (unsigned char)s[i];
        if (isspace(ch)) {
            if (w == 0 || prev_space) continue;
            out[w++] = ' ';
            prev_space = true;
        } else if (ch < 0x20 || ch == 0x7f) {
            continue;
        } else {
            out[w++] = (char)ch;
            prev_space = false;
        }
    }
    if (w == max_len && w > 0) {
        size_t tail = w;
        while (tail > 0 && ((unsigned char)out[tail - 1] & 0xC0) == 0x80) --tail;
        if (tail > 0) {
            unsigned char lead = (unsigned char)out[tail - 1];
            size_t need = 1;
            if ((lead & 0xE0) == 0xC0) need = 2;
            else if ((lead & 0xF0) == 0xE0) need = 3;
            else if ((lead & 0xF8) == 0xF0) need = 4;
            if (w - (tail - 1) < need) w = tail - 1;
        }
    }

    /* Strip trailing period / whitespace (git commit subject convention). */
    while (w > 0 && (isspace((unsigned char)out[w - 1]) ||
                     out[w - 1] == '.' || out[w - 1] == ';' || out[w - 1] == ',')) {
        --w;
    }
    out[w] = '\0';
    return w >= 3;
}

bool mcode_agent_parse_commit_msg_response(app_agent_kind agent, const char *raw, size_t len,
                                           char *out, size_t cap) {
    if (!out || cap < 2) return false;
    out[0] = '\0';
    mcode_str text;
    mcode_str_init(&text);
    bool ok = extract_one_shot_response_text(agent, raw, len, &text) &&
              mcode_agent_sanitize_commit_msg(mcode_str_cstr(&text), out, cap);
    mcode_str_free(&text);
    return ok;
}

static bool ascii_starts_with_ci(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return false;
        ++s;
        ++prefix;
    }
    return true;
}

static void strip_ansi_normalize(const char *raw, mcode_str *out) {
    mcode_str_clear(out);
    if (!raw) return;
    const char *p = raw;
    while (*p) {
        if ((unsigned char)*p == 0x1b && p[1] == '[') {
            p += 2;
            while (*p && !((*p >= '@' && *p <= '~'))) ++p;
            if (*p) ++p;
            continue;
        }
        if (*p == '\r') {
            if (p[1] == '\n') { ++p; continue; }
            ++p;
            continue;
        }
        if (*p == '\n' || *p == '\t' || (unsigned char)*p >= 0x20) {
            mcode_str_append(out, p, 1);
        }
        ++p;
    }
}

bool mcode_agent_sanitize_pr_desc(const char *raw,
                                  char *title_out, size_t title_cap,
                                  char *body_out, size_t body_cap) {
    if (title_out && title_cap > 0) title_out[0] = '\0';
    if (body_out && body_cap > 0) body_out[0] = '\0';
    if (!raw || !raw[0] || !title_out || title_cap < 4) return false;

    mcode_str norm;
    mcode_str_init(&norm);
    strip_ansi_normalize(raw, &norm);
    const char *s = mcode_str_cstr(&norm);

    /* Unwrap optional outer markdown code fence. */
    while (*s && (*s == ' ' || *s == '\t' || *s == '\n')) ++s;
    const char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n')) --end;
    if ((size_t)(end - s) > 6 && strncmp(s, "```", 3) == 0) {
        const char *nl = memchr(s, '\n', (size_t)(end - s));
        if (nl) {
            s = nl + 1;
            const char *last_nl = end;
            while (last_nl > s && last_nl[-1] != '\n') --last_nl;
            if ((size_t)(end - last_nl) >= 3 && strncmp(last_nl, "```", 3) == 0) {
                end = last_nl;
                while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n')) --end;
            }
        }
    }

    const char *title_start = NULL;
    size_t title_len = 0;
    const char *body_start = NULL;

    /* Pass 1: look for explicit TITLE: / BODY: markers. */
    const char *cur = s;
    while (cur < end) {
        const char *nl = memchr(cur, '\n', (size_t)(end - cur));
        const char *line_end = nl ? nl : end;
        const char *ls = cur;
        while (ls < line_end && (*ls == ' ' || *ls == '\t' || *ls == '*' || *ls == '#')) ++ls;
        size_t llen = (size_t)(line_end - ls);

        if (!title_start && llen >= 6 && ascii_starts_with_ci(ls, "title:")) {
            const char *val = ls + 6;
            while (val < line_end && (*val == ' ' || *val == '\t' || *val == '*')) ++val;
            title_start = val;
            title_len = (size_t)(line_end - val);
            if (!body_start && nl) body_start = nl + 1;
        } else if (title_start && llen >= 5 && ascii_starts_with_ci(ls, "body:")) {
            const char *val = ls + 5;
            while (val < line_end && (*val == ' ' || *val == '\t' || *val == '*')) ++val;
            body_start = (val < line_end) ? val : (nl ? nl + 1 : end);
            break;
        }
        cur = nl ? nl + 1 : end;
    }

    /* Pass 2 fallback: first non-empty line is title, remainder is body. */
    if (!title_start) {
        cur = s;
        while (cur < end) {
            const char *nl = memchr(cur, '\n', (size_t)(end - cur));
            const char *line_end = nl ? nl : end;
            const char *ls = cur;
            while (ls < line_end && (*ls == ' ' || *ls == '\t')) ++ls;
            if (ls < line_end) {
                title_start = ls;
                title_len = (size_t)(line_end - ls);
                body_start = nl ? nl + 1 : end;
                break;
            }
            cur = nl ? nl + 1 : end;
        }
    }

    if (!title_start || title_len == 0) {
        mcode_str_free(&norm);
        return false;
    }

    char raw_title[256];
    size_t copy_t = title_len < sizeof raw_title - 1 ? title_len : sizeof raw_title - 1;
    memcpy(raw_title, title_start, copy_t);
    raw_title[copy_t] = '\0';

    /* Reuse commit-msg single-line sanitizer for clean title punctuation/quotes. */
    bool ok = mcode_agent_sanitize_commit_msg(raw_title, title_out, title_cap);
    if (ok && body_out && body_cap > 1 && body_start && body_start < end) {
        while (body_start < end && (*body_start == '\n' || *body_start == ' ' || *body_start == '\t')) {
            if (*body_start != '\n') break;
            ++body_start;
        }
        const char *be = end;
        while (be > body_start && (be[-1] == '\n' || be[-1] == ' ' || be[-1] == '\t')) --be;
        /* Strip trailing ``` if body ended with a stray fence. */
        if ((size_t)(be - body_start) >= 3 && strncmp(be - 3, "```", 3) == 0) {
            be -= 3;
            while (be > body_start && (be[-1] == '\n' || be[-1] == ' ' || be[-1] == '\t')) --be;
        }
        size_t blen = (size_t)(be - body_start);
        if (blen >= body_cap) {
            blen = mcode_utf8_truncate_len(body_start, body_cap - 1);
        }
        if (blen > 0) {
            memcpy(body_out, body_start, blen);
            body_out[blen] = '\0';
        }
    }

    mcode_str_free(&norm);
    return ok;
}

bool mcode_agent_parse_pr_desc_response(app_agent_kind agent, const char *raw, size_t len,
                                        char *title_out, size_t title_cap,
                                        char *body_out, size_t body_cap) {
    if (title_out && title_cap > 0) title_out[0] = '\0';
    if (body_out && body_cap > 0) body_out[0] = '\0';
    mcode_str text;
    mcode_str_init(&text);
    bool ok = extract_one_shot_response_text(agent, raw, len, &text) &&
              mcode_agent_sanitize_pr_desc(mcode_str_cstr(&text),
                                           title_out, title_cap, body_out, body_cap);
    mcode_str_free(&text);
    return ok;
}

static int one_shot_effort_rank(const char *s) {
    if (!s || !s[0]) return -1;
    if (strcmp(s, "minimal") == 0) return 0;
    if (strcmp(s, "low") == 0)     return 1;
    if (strcmp(s, "medium") == 0)  return 2;
    if (strcmp(s, "high") == 0)    return 3;
    if (strcmp(s, "xhigh") == 0)   return 4;
    if (strcmp(s, "max") == 0)     return 5;
    if (strcmp(s, "ultra") == 0)   return 6;
    return -1;
}

static const char *pick_low_effort_for_option(const mcode_model_option *opt) {
    if (!opt || opt->effort_count <= 0) return "low";
    for (int i = 0; i < opt->effort_count; ++i) {
        if (strcmp(opt->efforts[i], "low") == 0) return opt->efforts[i];
    }
    const char *best = opt->efforts[0];
    int best_rank = one_shot_effort_rank(best);
    if (best_rank < 0) best_rank = 100;
    for (int i = 1; i < opt->effort_count; ++i) {
        int r = one_shot_effort_rank(opt->efforts[i]);
        if (r >= 0 && r < best_rank) {
            best = opt->efforts[i];
            best_rank = r;
        }
    }
    return best;
}

void mcode_agent_resolve_one_shot_low_effort(const mcode_model_catalog *cat,
                                             app_agent_kind agent,
                                             const char *model,
                                             char *out_model, size_t out_model_cap,
                                             char *out_effort, size_t out_effort_cap) {
    const char *in_model = model ? model : "";
    if (out_model && out_model_cap > 0) snprintf(out_model, out_model_cap, "%s", in_model);
    if (out_effort && out_effort_cap > 0) out_effort[0] = '\0';

    if (agent == APP_AGENT_CLAUDE || agent == APP_AGENT_CODEX) {
        const char *lookup = in_model;
        if (!lookup[0] && cat && agent >= 0 && agent < APP_AGENT_COUNT) {
            lookup = cat->cli_default_model[agent];
        }
        const mcode_model_option *opt = (cat && lookup[0])
            ? mcode_model_find(cat, agent, lookup) : NULL;
        const char *eff = pick_low_effort_for_option(opt);
        if (out_effort && out_effort_cap > 0) {
            snprintf(out_effort, out_effort_cap, "%s", eff);
        }
        return;
    }

    /* APP_AGENT_AGY: empty model uses CLI default with `--effort low`.
     * Explicit models encode effort in their slug and reject conflicting `--effort`. */
    if (!in_model[0]) {
        if (out_effort && out_effort_cap > 0) snprintf(out_effort, out_effort_cap, "low");
        return;
    }

    const char *dash = strrchr(in_model, '-');
    int cur_rank = (dash && dash > in_model) ? one_shot_effort_rank(dash + 1) : -1;
    size_t base_len = (cur_rank >= 0) ? (size_t)(dash - in_model) : strlen(in_model);
    if (base_len == 0 || base_len >= APP_MODEL_NAME_MAX - 10) return;

    char cand[APP_MODEL_NAME_MAX];
    if (cat && cat->count[APP_AGENT_AGY] > 0) {
        static const char *const k_tiers[] = { "low", "minimal", "medium" };
        static const int k_tier_ranks[] = { 1, 0, 2 };
        for (size_t i = 0; i < sizeof k_tiers / sizeof k_tiers[0]; ++i) {
            if (k_tier_ranks[i] >= 2 && cur_rank <= k_tier_ranks[i]) continue;
            snprintf(cand, sizeof cand, "%.*s-%s", (int)base_len, in_model, k_tiers[i]);
            if (mcode_model_find(cat, APP_AGENT_AGY, cand)) {
                if (out_model && out_model_cap > 0) snprintf(out_model, out_model_cap, "%s", cand);
                return;
            }
        }
        if (cur_rank >= 3 && !mcode_model_find(cat, APP_AGENT_AGY, in_model)) {
            snprintf(cand, sizeof cand, "%.*s-low", (int)base_len, in_model);
            if (out_model && out_model_cap > 0) snprintf(out_model, out_model_cap, "%s", cand);
        }
        return;
    }

    if (cur_rank >= 2) {
        snprintf(cand, sizeof cand, "%.*s-low", (int)base_len, in_model);
        if (out_model && out_model_cap > 0) snprintf(out_model, out_model_cap, "%s", cand);
    }
}

static bool str_contains_icase_local(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

static bool str_ends_with_icase_local(const char *s, const char *suffix) {
    if (!s || !suffix) return false;
    size_t slen = strlen(s);
    size_t flen = strlen(suffix);
    if (flen > slen) return false;
    return str_eq_ci_local(s + (slen - flen), suffix);
}

static bool model_id_has_token(const char *id, const char *tok) {
    if (!id || !tok || !tok[0]) return false;
    size_t tlen = strlen(tok);
    for (const char *p = id; *p; ++p) {
        bool left_ok = (p == id || !isalnum((unsigned char)p[-1]));
        if (!left_ok) continue;
        size_t i = 0;
        while (i < tlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)tok[i])) {
            ++i;
        }
        if (i == tlen && (!p[tlen] || !isalnum((unsigned char)p[tlen]))) {
            return true;
        }
    }
    return false;
}

static const mcode_model_option *find_live_fast_model(const mcode_model_catalog *cat,
                                                      app_agent_kind agent,
                                                      const char *const *families,
                                                      size_t family_count,
                                                      bool require_low_or_untiered) {
    for (size_t fi = 0; fi < family_count; ++fi) {
        const mcode_model_option *fallback_untiered = NULL;
        for (int i = 0; i < cat->count[agent]; ++i) {
            const mcode_model_option *opt = &cat->items[agent][i];
            if (!model_id_has_token(opt->id, families[fi])) continue;
            if (!require_low_or_untiered) return opt;
            if (str_ends_with_icase_local(opt->id, "-low") ||
                str_ends_with_icase_local(opt->id, "-minimal")) {
                return opt;
            }
            const char *dash = strrchr(opt->id, '-');
            int rank = (dash && dash > opt->id) ? one_shot_effort_rank(dash + 1) : -1;
            if (rank < 0 && !fallback_untiered) fallback_untiered = opt;
        }
        if (fallback_untiered) return fallback_untiered;
    }
    return NULL;
}

bool mcode_agent_resolve_one_shot_fast_model(const mcode_model_catalog *cat,
                                             app_agent_kind agent,
                                             const char *current_model,
                                             char *out_model, size_t out_model_cap,
                                             char *out_effort, size_t out_effort_cap) {
    if (!cat || agent < 0 || agent >= APP_AGENT_COUNT) return false;
    const char *cur = current_model ? current_model : "";

    /* Match only against live-discovered CLI models using version-agnostic family names
     * so model renames/removals never pass stale slugs and automatically fall back. */
    if (agent == APP_AGENT_AGY) {
        if (!cat->loaded_agy || cat->count[APP_AGENT_AGY] <= 0) return false;
        static const char *const k_agy_families[] = {
            "helium", "flash", "hydrogen", "lite", "mini", "nano"
        };
        for (size_t i = 0; i < sizeof k_agy_families / sizeof k_agy_families[0]; ++i) {
            if (model_id_has_token(cur, k_agy_families[i])) return false;
        }
        const mcode_model_option *chosen = find_live_fast_model(
            cat, APP_AGENT_AGY, k_agy_families,
            sizeof k_agy_families / sizeof k_agy_families[0], true);
        if (!chosen) return false;
        if (out_model && out_model_cap > 0) snprintf(out_model, out_model_cap, "%s", chosen->id);
        if (out_effort && out_effort_cap > 0) out_effort[0] = '\0';
        return true;
    }

    if (agent == APP_AGENT_CLAUDE) {
        if (!cat->loaded_claude || cat->count[APP_AGENT_CLAUDE] <= 0) return false;
        if (model_id_has_token(cur, "haiku")) return false;
        static const char *const k_claude_families[] = { "haiku" };
        const mcode_model_option *chosen = mcode_model_find(cat, APP_AGENT_CLAUDE, "haiku");
        if (!chosen) {
            chosen = find_live_fast_model(cat, APP_AGENT_CLAUDE, k_claude_families, 1, false);
        }
        if (!chosen) return false;
        if (out_model && out_model_cap > 0) snprintf(out_model, out_model_cap, "%s", chosen->id);
        if (out_effort && out_effort_cap > 0) {
            snprintf(out_effort, out_effort_cap, "%s", pick_low_effort_for_option(chosen));
        }
        return true;
    }

    if (agent == APP_AGENT_CODEX) {
        if (!cat->loaded_codex || cat->count[APP_AGENT_CODEX] <= 0) return false;
        static const char *const k_codex_families[] = { "spark", "mini", "nano" };
        for (size_t i = 0; i < sizeof k_codex_families / sizeof k_codex_families[0]; ++i) {
            if (model_id_has_token(cur, k_codex_families[i])) return false;
        }
        const mcode_model_option *chosen = find_live_fast_model(
            cat, APP_AGENT_CODEX, k_codex_families,
            sizeof k_codex_families / sizeof k_codex_families[0], false);
        if (!chosen) return false;
        if (out_model && out_model_cap > 0) snprintf(out_model, out_model_cap, "%s", chosen->id);
        if (out_effort && out_effort_cap > 0) {
            snprintf(out_effort, out_effort_cap, "%s", pick_low_effort_for_option(chosen));
        }
        return true;
    }

    return false;
}

static mcode_proc *spawn_one_shot_resolved(app_agent_kind agent, const char *bin,
                                           const char *resolved_model,
                                           const char *resolved_effort,
                                           const char *workdir,
                                           const char *sys_prompt,
                                           const char *prompt, const char *agy_timeout_s,
                                           mcode_proc_bytes_fn on_bytes,
                                           mcode_proc_exit_fn on_exit, void *user) {
    char codex_effort_cfg[64] = "";
    const char *argv[32];
    int n = 0;
    bool use_stdin = false;

    if (agent == APP_AGENT_CLAUDE) {
        use_stdin = true;
        argv[n++] = bin;
        argv[n++] = "-p";
        argv[n++] = "--output-format";
        argv[n++] = "json";
        argv[n++] = "--no-session-persistence";
        argv[n++] = "--disable-slash-commands";
        argv[n++] = "--strict-mcp-config";
        argv[n++] = "--no-chrome";
        argv[n++] = "--tools";
        argv[n++] = "";
        if (sys_prompt && sys_prompt[0]) {
            argv[n++] = "--system-prompt";
            argv[n++] = sys_prompt;
        }
        if (resolved_effort && resolved_effort[0]) {
            argv[n++] = "--effort";
            argv[n++] = resolved_effort;
        }
        if (resolved_model && resolved_model[0]) {
            argv[n++] = "--model";
            argv[n++] = resolved_model;
        }
    } else if (agent == APP_AGENT_CODEX) {
        use_stdin = true;
        argv[n++] = bin;
        argv[n++] = "exec";
        argv[n++] = "--json";
        argv[n++] = "--ephemeral";
        argv[n++] = "--skip-git-repo-check";
        argv[n++] = "-s";
        argv[n++] = "read-only";
        argv[n++] = "-c";
        argv[n++] = "mcp_servers={}";
        if (resolved_effort && resolved_effort[0]) {
            snprintf(codex_effort_cfg, sizeof codex_effort_cfg,
                     "model_reasoning_effort=\"%s\"", resolved_effort);
            argv[n++] = "-c";
            argv[n++] = codex_effort_cfg;
        }
        if (workdir && workdir[0]) {
            argv[n++] = "--cd";
            argv[n++] = workdir;
        }
        if (resolved_model && resolved_model[0]) {
            argv[n++] = "-m";
            argv[n++] = resolved_model;
        }
        argv[n++] = "-";
    } else { /* APP_AGENT_AGY */
        /* Deny all tool actions in headless one-shot mode so the agent cannot
         * trigger an interactive permission prompt (which headless mode soft-denies
         * by canceling the turn with an empty response and exit code 0) or execute
         * side effects when summarizing prompts or diffs. */
        static const char k_agy_one_shot_settings[] =
            "{\"permissions\":{\"deny\":["
            "\"command(*)\",\"read_file(*)\",\"write_file(*)\","
            "\"read_url(*)\",\"execute_url(*)\",\"mcp(*)\""
            "]}}";
        argv[n++] = bin;
        argv[n++] = "-p";
        argv[n++] = prompt;
        argv[n++] = "--output-format";
        argv[n++] = "stream-json";
        argv[n++] = "--disable-slash-commands";
        argv[n++] = "--settings";
        argv[n++] = k_agy_one_shot_settings;
        argv[n++] = "--print-timeout";
        argv[n++] = (agy_timeout_s && agy_timeout_s[0]) ? agy_timeout_s : "30s";
        if (resolved_model && resolved_model[0]) {
            argv[n++] = "--model";
            argv[n++] = resolved_model;
        }
        if (resolved_effort && resolved_effort[0]) {
            argv[n++] = "--effort";
            argv[n++] = resolved_effort;
        }
    }
    argv[n] = NULL;

    mcode_proc *proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = argv,
        .cwd = (workdir && workdir[0]) ? workdir : NULL,
        .merge_stderr = false,
        .open_stdin = use_stdin,
        .on_bytes = on_bytes,
        .on_exit = on_exit,
        .user = user,
    });
    if (proc && use_stdin) {
        if (prompt && prompt[0]) {
            (void)mcode_proc_write(proc, prompt, strlen(prompt));
        }
        mcode_proc_close_stdin(proc);
    }
    return proc;
}

static bool one_shot_stdout_has_terminal_event(app_agent_kind agent,
                                               const char *raw, size_t len) {
    if (!raw || len == 0) return false;
    const char *p = raw;
    const char *end = raw + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        if (!nl) break; /* Only inspect complete lines for early return */
        size_t line_len = (size_t)(nl - p);
        while (line_len > 0 && p[line_len - 1] == '\r') --line_len;
        const char *trim = p;
        size_t tlen = line_len;
        while (tlen > 0 && isspace((unsigned char)*trim)) { ++trim; --tlen; }
        while (tlen > 0 && isspace((unsigned char)trim[tlen - 1])) --tlen;

        if (tlen >= 2 && trim[0] == '{') {
            yyjson_doc *doc = yyjson_read(trim, tlen, 0);
            if (doc) {
                yyjson_val *root = yyjson_doc_get_root(doc);
                bool terminal = false;
                if (yyjson_is_obj(root)) {
                    if (agent == APP_AGENT_CLAUDE) {
                        const char *type = jstr(root, "type");
                        yyjson_val *ev = yyjson_obj_get(root, "is_error");
                        bool is_err = yyjson_is_bool(ev) && yyjson_get_bool(ev);
                        if (type && strcmp(type, "result") == 0 && !is_err) {
                            const char *res = jstr(root, "result");
                            if (res && res[0]) terminal = true;
                        }
                    } else if (agent == APP_AGENT_CODEX) {
                        const char *type = jstr(root, "type");
                        if (type && strcmp(type, "turn.completed") == 0) {
                            terminal = true;
                        }
                    } else { /* APP_AGENT_AGY */
                        const char *event = jstr(root, "event");
                        if (event && strcmp(event, "result") == 0) {
                            yyjson_val *ro = yyjson_obj_get(root, "result");
                            const char *st = jstr(ro, "status");
                            const char *resp = jstr(ro, "response");
                            if (resp && resp[0] && (!st || strcmp(st, "SUCCESS") == 0)) {
                                terminal = true;
                            }
                        } else if (!event) {
                            const char *st = jstr(root, "status");
                            const char *resp = jstr(root, "response");
                            if (resp && resp[0] && (!st || strcmp(st, "SUCCESS") == 0)) {
                                terminal = true;
                            }
                        }
                    }
                }
                yyjson_doc_free(doc);
                if (terminal) return true;
            }
        }
        p = nl + 1;
    }
    return false;
}

static void copy_first_clean_line(const char *raw, size_t len, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!raw || len == 0) return;

    const char *p = raw;
    const char *end = raw + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t line_len = nl ? (size_t)(nl - p) : (size_t)(end - p);
        while (line_len > 0 && p[line_len - 1] == '\r') --line_len;

        const char *seg = p;
        size_t seg_len = line_len;
        for (size_t i = 0; i < line_len; ++i) {
            if (p[i] == '\r') {
                seg = p + i + 1;
                seg_len = line_len - (i + 1);
            }
        }

        char tmp[256];
        strip_ansi_into(seg, seg_len, tmp, sizeof tmp);
        char *s = tmp;
        while (*s && isspace((unsigned char)*s)) ++s;
        size_t sl = strlen(s);
        while (sl > 0 && isspace((unsigned char)s[sl - 1])) s[--sl] = '\0';
        if (sl > 0) {
            snprintf(out, cap, "%s", s);
            return;
        }
        if (!nl) break;
        p = nl + 1;
    }
}

static void summarize_one_shot_failure(const mcode_str *stdout_buf,
                                       const mcode_str *stderr_buf,
                                       char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';

    if (stdout_buf && stdout_buf->len > 0) {
        const char *p = mcode_str_cstr(stdout_buf);
        const char *end = p + stdout_buf->len;
        while (p < end) {
            const char *nl = memchr(p, '\n', (size_t)(end - p));
            size_t line_len = nl ? (size_t)(nl - p) : (size_t)(end - p);
            while (line_len > 0 && p[line_len - 1] == '\r') --line_len;

            const char *trim = p;
            size_t tlen = line_len;
            while (tlen > 0 && isspace((unsigned char)*trim)) { ++trim; --tlen; }
            while (tlen > 0 && isspace((unsigned char)trim[tlen - 1])) --tlen;
            if (tlen >= 2 && trim[0] == '{') {
                yyjson_doc *doc = yyjson_read(trim, tlen, 0);
                if (doc) {
                    yyjson_val *root = yyjson_doc_get_root(doc);
                    if (yyjson_is_obj(root)) {
                        yyjson_val *res = yyjson_obj_get(root, "result");
                        yyjson_val *src = yyjson_is_obj(res) ? res : root;
                        yyjson_val *err_v = yyjson_obj_get(root, "is_error");
                        bool is_err = yyjson_is_bool(err_v) && yyjson_get_bool(err_v);
                        const char *err_s = jstr(src, "error");
                        if ((!err_s || !err_s[0]) && is_err) err_s = jstr(root, "result");
                        if (!err_s || !err_s[0]) err_s = jstr(root, "message");
                        if (err_s && err_s[0]) {
                            copy_first_clean_line(err_s, strlen(err_s), out, cap);
                        } else {
                            yyjson_val *denied = yyjson_obj_get(src, "denied_actions");
                            if (yyjson_is_arr(denied) && yyjson_arr_size(denied) > 0) {
                                yyjson_val *first = yyjson_arr_get_first(denied);
                                const char *disp = jstr(first, "display_name");
                                const char *act = jstr(first, "action");
                                snprintf(out, cap, "denied tool action: %s",
                                         (disp && disp[0]) ? disp
                                                           : ((act && act[0]) ? act : "unknown"));
                            } else {
                                const char *status = jstr(src, "status");
                                if (status && status[0] && strcmp(status, "SUCCESS") != 0) {
                                    snprintf(out, cap, "status=%s", status);
                                }
                            }
                        }
                    }
                    yyjson_doc_free(doc);
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
    }

    if (!out[0] && stderr_buf && stderr_buf->len > 0) {
        copy_first_clean_line(mcode_str_cstr(stderr_buf), stderr_buf->len, out, cap);
    }
    if (!out[0]) {
        if (!stdout_buf || stdout_buf->len == 0) {
            snprintf(out, cap, "empty stdout");
        } else {
            snprintf(out, cap, "unparseable output (%zu bytes)", stdout_buf->len);
        }
    }
}

static void on_one_shot_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    one_shot_run *os = (one_shot_run *)user;
    mcode_mutex_lock(&os->mu);
    if (is_stderr) {
        if (os->stderr_buf.len < 4 * 1024) {
            mcode_str_append(&os->stderr_buf, data, len);
        }
    } else if (os->stdout_buf.len < 64 * 1024) {
        mcode_str_append(&os->stdout_buf, data, len);
    }
    mcode_mutex_unlock(&os->mu);
}

static void on_one_shot_exit(int exit_code, bool killed, void *user) {
    one_shot_run *os = (one_shot_run *)user;
    mcode_mutex_lock(&os->mu);
    os->exit_code = exit_code;
    os->killed = killed;
    os->finished = true;
    mcode_mutex_unlock(&os->mu);
}

static void one_shot_spec_clear(one_shot_spec *sp) {
    if (!sp) return;
    free(sp->bin);     sp->bin = NULL;
    free(sp->model);      sp->model = NULL;
    free(sp->effort);     sp->effort = NULL;
    free(sp->workdir);    sp->workdir = NULL;
    free(sp->sys_prompt); sp->sys_prompt = NULL;
    free(sp->prompt);     sp->prompt = NULL;
    sp->agy_timeout[0] = '\0';
}

static bool one_shot_spec_set(one_shot_spec *sp, app_agent_kind agent, const char *bin,
                              const char *model, const char *effort, const char *workdir,
                              const char *sys_prompt, const char *prompt,
                              const char *agy_timeout_s) {
    one_shot_spec_clear(sp);
    if (!sp || !bin || !bin[0] || !prompt) return false;
    sp->agent = agent;
    sp->bin = dup_or_null(bin);
    sp->model = dup_or_null(model ? model : "");
    sp->effort = dup_or_null(effort ? effort : "");
    sp->workdir = (workdir && workdir[0]) ? dup_or_null(workdir) : NULL;
    sp->sys_prompt = (sys_prompt && sys_prompt[0]) ? dup_or_null(sys_prompt) : NULL;
    sp->prompt = dup_or_null(prompt);
    snprintf(sp->agy_timeout, sizeof sp->agy_timeout, "%s",
             (agy_timeout_s && agy_timeout_s[0]) ? agy_timeout_s : "30s");
    if (!sp->bin || !sp->model || !sp->effort || !sp->prompt ||
        (workdir && workdir[0] && !sp->workdir) ||
        (sys_prompt && sys_prompt[0] && !sp->sys_prompt)) {
        one_shot_spec_clear(sp);
        return false;
    }
    return true;
}

/* ---- Warm persistent one-shot worker pool (AGY ACP & Codex app-server) ---- */

struct warm_one_shot_worker {
    app_agent_kind agent;
    char bin[APP_CLI_PATH_MAX];
    char cwd[MCODE_PATH_MAX];
    mcode_proc *proc;
    mcode_mutex mu;
    mcode_str line_buf;
    mcode_str resp_text;
    mcode_str err_text;
    bool initialized;
    bool init_failed;
    bool proc_exited;
    bool busy;
    bool req_done;
    bool req_ok;
    int next_rpc_id;
    int pending_init_id;
    int pending_sess_id;
    int pending_model_id;
    int pending_prompt_id;
    char active_sess[MCODE_SESSION_MAX];
    char *req_model;
    char *req_effort;
    char *req_sys_inst;
    char *req_prompt;
    double last_activity_mono;
};

struct mcode_one_shot_pool {
    warm_one_shot_worker workers[APP_AGENT_COUNT];
    char empty_cwd[MCODE_PATH_MAX];
};

static const double k_warm_one_shot_idle_ttl_s = 180.0;
static const double k_warm_one_shot_init_timeout_s = 2.5;

static const char *warm_pool_ensure_empty_cwd(mcode_one_shot_pool *pool) {
    if (!pool) return NULL;
    if (pool->empty_cwd[0]) return pool->empty_cwd;

    char base[MCODE_PATH_MAX] = "";
#ifdef _WIN32
    DWORD tn = GetTempPathA((DWORD)sizeof base, base);
    if (tn == 0 || tn >= sizeof base) return NULL;
    unsigned long pid = (unsigned long)GetCurrentProcessId();
    static volatile long g_os_dir_seq = 0;
    unsigned long seq = (unsigned long)InterlockedIncrement(&g_os_dir_seq);
#else
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    snprintf(base, sizeof base, "%s", tmp);
    unsigned long pid = (unsigned long)getpid();
    static unsigned long g_os_dir_seq = 0;
    unsigned long seq = __sync_add_and_fetch(&g_os_dir_seq, 1UL);
#endif
    size_t blen = strlen(base);
    while (blen > 1 && (base[blen - 1] == '/' || base[blen - 1] == '\\')) {
        base[--blen] = '\0';
    }
    char dir[MCODE_PATH_MAX];
    int n = snprintf(dir, sizeof dir, "%s/mcode-os-%lu-%lu", base, pid, seq);
    if (n <= 0 || (size_t)n >= sizeof dir) return NULL;
#ifdef _WIN32
    if (_mkdir(dir) != 0) return NULL;
#else
    if (mkdir(dir, 0700) != 0) return NULL;
#endif
    snprintf(pool->empty_cwd, sizeof pool->empty_cwd, "%s", dir);
    return pool->empty_cwd;
}

static void warm_worker_clear_req_locked(warm_one_shot_worker *w) {
    free(w->req_model);    w->req_model = NULL;
    free(w->req_effort);   w->req_effort = NULL;
    free(w->req_sys_inst); w->req_sys_inst = NULL;
    free(w->req_prompt);   w->req_prompt = NULL;
    w->active_sess[0] = '\0';
    w->pending_sess_id = 0;
    w->pending_model_id = 0;
    w->pending_prompt_id = 0;
}

static void warm_worker_reset(warm_one_shot_worker *w, bool immediate_kill, bool keep_init_failed) {
    if (!w) return;
    mcode_mutex_lock(&w->mu);
    mcode_proc *p = w->proc;
    w->proc = NULL;
    mcode_mutex_unlock(&w->mu);

    if (p) {
        mcode_proc_destroy_timeout(p, immediate_kill ? 0 : 80);
    }

    /* Reset state AFTER p's reader thread is joined so on_warm_exit cannot race. */
    mcode_mutex_lock(&w->mu);
    w->initialized = false;
    if (!keep_init_failed) w->init_failed = false;
    w->proc_exited = false;
    w->busy = false;
    w->req_done = false;
    w->req_ok = false;
    w->pending_init_id = 0;
    warm_worker_clear_req_locked(w);
    mcode_str_clear(&w->line_buf);
    mcode_str_clear(&w->resp_text);
    mcode_str_clear(&w->err_text);
    mcode_mutex_unlock(&w->mu);
}

static bool warm_send_initialize(app_agent_kind agent, mcode_proc *proc, int rpc_id) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", rpc_id);
    yyjson_mut_obj_add_str(doc, root, "method", "initialize");
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    if (agent == APP_AGENT_AGY) {
        yyjson_mut_obj_add_int(doc, params, "protocolVersion", 1);
        yyjson_mut_obj_add_val(doc, params, "clientCapabilities", yyjson_mut_obj(doc));
    } else {
        yyjson_mut_val *ci = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, ci, "name", "mcode");
        yyjson_mut_obj_add_str(doc, ci, "version", "1.0");
        yyjson_mut_obj_add_val(doc, params, "clientInfo", ci);
    }
    yyjson_mut_obj_add_val(doc, root, "params", params);
    bool ok = send_json_doc(proc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

static bool warm_send_codex_initialized(mcode_proc *proc) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_str(doc, root, "method", "initialized");
    bool ok = send_json_doc(proc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

static bool warm_send_session_open(app_agent_kind agent, mcode_proc *proc, int rpc_id,
                                   const char *cwd, const char *model, const char *sys_inst) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", rpc_id);
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    if (agent == APP_AGENT_AGY) {
        yyjson_mut_obj_add_str(doc, root, "method", "session/new");
        yyjson_mut_obj_add_strcpy(doc, params, "cwd", (cwd && cwd[0]) ? cwd : ".");
        yyjson_mut_obj_add_val(doc, params, "mcpServers", yyjson_mut_arr(doc));
    } else {
        yyjson_mut_obj_add_str(doc, root, "method", "thread/start");
        yyjson_mut_obj_add_strcpy(doc, params, "cwd", (cwd && cwd[0]) ? cwd : ".");
        yyjson_mut_obj_add_bool(doc, params, "ephemeral", true);
        yyjson_mut_obj_add_str(doc, params, "approvalPolicy", "never");
        yyjson_mut_obj_add_str(doc, params, "sandbox", "read-only");
        if (model && model[0]) yyjson_mut_obj_add_strcpy(doc, params, "model", model);
        if (sys_inst && sys_inst[0]) {
            yyjson_mut_obj_add_strcpy(doc, params, "baseInstructions", sys_inst);
        }
    }
    yyjson_mut_obj_add_val(doc, root, "params", params);
    bool ok = send_json_doc(proc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

static bool warm_send_agy_set_model(mcode_proc *proc, int rpc_id,
                                    const char *session_id, const char *model_id) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", rpc_id);
    yyjson_mut_obj_add_str(doc, root, "method", "session/set_model");
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, params, "sessionId", session_id);
    yyjson_mut_obj_add_strcpy(doc, params, "modelId", model_id);
    yyjson_mut_obj_add_val(doc, root, "params", params);
    bool ok = send_json_doc(proc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

static bool warm_send_prompt(app_agent_kind agent, mcode_proc *proc, int rpc_id,
                             const char *session_id, const char *cwd,
                             const char *model, const char *effort, const char *prompt) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", rpc_id);
    yyjson_mut_val *params = yyjson_mut_obj(doc);
    if (agent == APP_AGENT_AGY) {
        yyjson_mut_obj_add_str(doc, root, "method", "session/prompt");
        yyjson_mut_obj_add_strcpy(doc, params, "sessionId", session_id);
        yyjson_mut_val *arr = yyjson_mut_arr(doc);
        yyjson_mut_val *part = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, part, "type", "text");
        yyjson_mut_obj_add_strcpy(doc, part, "text", prompt ? prompt : "");
        yyjson_mut_arr_append(arr, part);
        yyjson_mut_obj_add_val(doc, params, "prompt", arr);
    } else {
        yyjson_mut_obj_add_str(doc, root, "method", "turn/start");
        yyjson_mut_obj_add_strcpy(doc, params, "threadId", session_id);
        yyjson_mut_val *inp = yyjson_mut_arr(doc);
        yyjson_mut_val *part = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, part, "type", "text");
        yyjson_mut_obj_add_strcpy(doc, part, "text", prompt ? prompt : "");
        yyjson_mut_arr_append(inp, part);
        yyjson_mut_obj_add_val(doc, params, "input", inp);
        if (cwd && cwd[0]) yyjson_mut_obj_add_strcpy(doc, params, "cwd", cwd);
        yyjson_mut_obj_add_str(doc, params, "approvalPolicy", "never");
        yyjson_mut_val *sp = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, sp, "type", "readOnly");
        yyjson_mut_obj_add_val(doc, params, "sandboxPolicy", sp);
        if (model && model[0]) yyjson_mut_obj_add_strcpy(doc, params, "model", model);
        if (effort && effort[0]) yyjson_mut_obj_add_strcpy(doc, params, "effort", effort);
    }
    yyjson_mut_obj_add_val(doc, root, "params", params);
    bool ok = send_json_doc(proc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

static void warm_reply_deny_server_request(app_agent_kind agent, mcode_proc *proc,
                                           yyjson_val *id_val, const char *method) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    if (yyjson_is_str(id_val)) {
        yyjson_mut_obj_add_strcpy(doc, root, "id", yyjson_get_str(id_val));
    } else {
        yyjson_mut_obj_add_sint(doc, root, "id", yyjson_get_sint(id_val));
    }
    if (agent == APP_AGENT_AGY && strcmp(method, "session/request_permission") == 0) {
        yyjson_mut_val *res = yyjson_mut_obj(doc);
        yyjson_mut_val *out = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, out, "outcome", "cancelled");
        yyjson_mut_obj_add_val(doc, res, "outcome", out);
        yyjson_mut_obj_add_val(doc, root, "result", res);
    } else if (agent == APP_AGENT_AGY && strcmp(method, "elicitation/create") == 0) {
        yyjson_mut_val *res = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, res, "action", "decline");
        yyjson_mut_obj_add_val(doc, root, "result", res);
    } else if (agent == APP_AGENT_CODEX && str_contains_icase_local(method, "requestUserInput")) {
        yyjson_mut_val *res = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_val(doc, res, "answers", yyjson_mut_obj(doc));
        yyjson_mut_obj_add_val(doc, root, "result", res);
    } else if (agent == APP_AGENT_CODEX && str_contains_icase_local(method, "approval")) {
        yyjson_mut_val *res = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, res, "decision", "decline");
        yyjson_mut_obj_add_val(doc, root, "result", res);
    } else {
        yyjson_mut_val *err = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_int(doc, err, "code", -32601);
        yyjson_mut_obj_add_str(doc, err, "message", "denied in one-shot mode");
        yyjson_mut_obj_add_val(doc, root, "error", err);
    }
    (void)send_json_doc(proc, doc);
    yyjson_mut_doc_free(doc);
}

static bool warm_agy_pick_low_from_session_models(yyjson_val *models_obj, const char *cur_model,
                                                  char *out_model, size_t cap) {
    if (!yyjson_is_obj(models_obj) || !cur_model || !cur_model[0] || !out_model || cap == 0) {
        return false;
    }
    const char *dash = strrchr(cur_model, '-');
    int rank = (dash && dash > cur_model) ? one_shot_effort_rank(dash + 1) : -1;
    if (rank < 2) return false;
    size_t base_len = (size_t)(dash - cur_model);
    if (base_len == 0 || base_len >= APP_MODEL_NAME_MAX - 8) return false;
    char cand[APP_MODEL_NAME_MAX];
    snprintf(cand, sizeof cand, "%.*s-low", (int)base_len, cur_model);
    yyjson_val *avail = yyjson_obj_get(models_obj, "availableModels");
    if (!yyjson_is_arr(avail)) return false;
    size_t idx, max;
    yyjson_val *item;
    yyjson_arr_foreach(avail, idx, max, item) {
        const char *mid = jstr(item, "modelId");
        if (mid && strcmp(mid, cand) == 0) {
            snprintf(out_model, cap, "%s", cand);
            return true;
        }
    }
    return false;
}

static void warm_worker_handle_line(warm_one_shot_worker *w, mcode_proc *proc,
                                    const char *line, size_t len) {
    while (len > 0 && isspace((unsigned char)*line)) { ++line; --len; }
    while (len > 0 && isspace((unsigned char)line[len - 1])) --len;
    if (len < 2 || line[0] != '{') return;

    yyjson_doc *doc = yyjson_read(line, len, 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return;
    }

    const char *method = jstr(root, "method");
    yyjson_val *id_v = yyjson_obj_get(root, "id");

    /* 1. Server-initiated request (permissions / elicitation / approvals): decline immediately. */
    if (method && method[0] && id_v && !yyjson_is_null(id_v)) {
        warm_reply_deny_server_request(w->agent, proc, id_v, method);
        yyjson_doc_free(doc);
        return;
    }

    /* 2. Response to one of our JSON-RPC requests. */
    if ((!method || !method[0]) && id_v && yyjson_is_int(id_v)) {
        int resp_id = (int)yyjson_get_sint(id_v);
        yyjson_val *err_obj = yyjson_obj_get(root, "error");
        yyjson_val *res_obj = yyjson_obj_get(root, "result");
        const char *err_msg = yyjson_is_obj(err_obj) ? jstr(err_obj, "message") : NULL;

        int send_kind = 0; /* 1=sess_open, 2=agy_set_model, 3=prompt */
        bool send_codex_inited = false;
        int next_id = 0;
        char s_cwd[MCODE_PATH_MAX] = "";
        char s_sid[MCODE_SESSION_MAX] = "";
        char s_model[APP_MODEL_NAME_MAX] = "";
        char s_effort[APP_EFFORT_NAME_MAX] = "";
        char *s_sys = NULL;
        char *s_prompt = NULL;

        mcode_mutex_lock(&w->mu);
        if (resp_id == w->pending_init_id && w->pending_init_id > 0) {
            w->pending_init_id = 0;
            if (err_obj) {
                w->init_failed = true;
                if (err_msg && err_msg[0]) mcode_str_set(&w->err_text, err_msg);
                if (w->busy) { w->req_done = true; w->req_ok = false; }
            } else {
                w->initialized = true;
                w->last_activity_mono = mcode_now_mono();
                if (w->agent == APP_AGENT_CODEX) send_codex_inited = true;
                if (w->busy && w->req_prompt) {
                    next_id = ++w->next_rpc_id;
                    w->pending_sess_id = next_id;
                    snprintf(s_cwd, sizeof s_cwd, "%s", w->cwd);
                    snprintf(s_model, sizeof s_model, "%s", w->req_model ? w->req_model : "");
                    s_sys = w->req_sys_inst ? dup_or_null(w->req_sys_inst) : NULL;
                    send_kind = 1;
                }
            }
        } else if (resp_id == w->pending_sess_id && w->pending_sess_id > 0) {
            w->pending_sess_id = 0;
            if (err_obj || !yyjson_is_obj(res_obj)) {
                if (err_msg && err_msg[0]) mcode_str_set(&w->err_text, err_msg);
                w->req_done = true;
                w->req_ok = false;
            } else if (w->agent == APP_AGENT_AGY) {
                const char *sid = jstr(res_obj, "sessionId");
                if (!sid || !sid[0]) {
                    mcode_str_set(&w->err_text, "ACP session/new returned no sessionId");
                    w->req_done = true;
                    w->req_ok = false;
                } else {
                    snprintf(w->active_sess, sizeof w->active_sess, "%s", sid);
                    snprintf(s_sid, sizeof s_sid, "%s", sid);
                    yyjson_val *models_obj = yyjson_obj_get(res_obj, "models");
                    const char *cur_model = jstr(models_obj, "currentModelId");
                    char want_model[APP_MODEL_NAME_MAX] = "";
                    if (w->req_model && w->req_model[0]) {
                        snprintf(want_model, sizeof want_model, "%s", w->req_model);
                    } else if (w->req_effort && strcmp(w->req_effort, "low") == 0) {
                        (void)warm_agy_pick_low_from_session_models(models_obj, cur_model,
                                                                    want_model, sizeof want_model);
                    }
                    if (want_model[0] && (!cur_model || strcmp(cur_model, want_model) != 0)) {
                        next_id = ++w->next_rpc_id;
                        w->pending_model_id = next_id;
                        snprintf(s_model, sizeof s_model, "%s", want_model);
                        send_kind = 2;
                    } else {
                        next_id = ++w->next_rpc_id;
                        w->pending_prompt_id = next_id;
                        s_prompt = w->req_prompt ? dup_or_null(w->req_prompt) : NULL;
                        send_kind = 3;
                    }
                }
            } else { /* APP_AGENT_CODEX */
                yyjson_val *th = yyjson_obj_get(res_obj, "thread");
                const char *tid = yyjson_is_obj(th) ? jstr(th, "id") : NULL;
                if (!tid || !tid[0]) tid = jstr(res_obj, "threadId");
                if (!tid || !tid[0]) {
                    mcode_str_set(&w->err_text, "Codex thread/start returned no threadId");
                    w->req_done = true;
                    w->req_ok = false;
                } else {
                    snprintf(w->active_sess, sizeof w->active_sess, "%s", tid);
                    snprintf(s_sid, sizeof s_sid, "%s", tid);
                    snprintf(s_cwd, sizeof s_cwd, "%s", w->cwd);
                    snprintf(s_model, sizeof s_model, "%s", w->req_model ? w->req_model : "");
                    snprintf(s_effort, sizeof s_effort, "%s", w->req_effort ? w->req_effort : "");
                    s_prompt = w->req_prompt ? dup_or_null(w->req_prompt) : NULL;
                    next_id = ++w->next_rpc_id;
                    w->pending_prompt_id = next_id;
                    send_kind = 3;
                }
            }
        } else if (resp_id == w->pending_model_id && w->pending_model_id > 0) {
            w->pending_model_id = 0;
            if (err_obj) {
                if (err_msg && err_msg[0]) mcode_str_set(&w->err_text, err_msg);
                w->req_done = true;
                w->req_ok = false;
            } else {
                next_id = ++w->next_rpc_id;
                w->pending_prompt_id = next_id;
                snprintf(s_sid, sizeof s_sid, "%s", w->active_sess);
                s_prompt = w->req_prompt ? dup_or_null(w->req_prompt) : NULL;
                send_kind = 3;
            }
        } else if (resp_id == w->pending_prompt_id && w->pending_prompt_id > 0) {
            if (w->agent == APP_AGENT_AGY) {
                w->pending_prompt_id = 0;
                if (err_obj) {
                    if (err_msg && err_msg[0]) mcode_str_set(&w->err_text, err_msg);
                    w->req_ok = false;
                } else {
                    w->req_ok = (w->resp_text.len > 0);
                }
                w->req_done = true;
                w->last_activity_mono = mcode_now_mono();
            } else if (err_obj) {
                w->pending_prompt_id = 0;
                if (err_msg && err_msg[0]) mcode_str_set(&w->err_text, err_msg);
                w->req_ok = false;
                w->req_done = true;
                w->last_activity_mono = mcode_now_mono();
            }
        }
        mcode_mutex_unlock(&w->mu);

        bool send_ok = true;
        if (send_codex_inited) {
            send_ok = warm_send_codex_initialized(proc);
        }
        if (send_ok && send_kind == 1) {
            send_ok = warm_send_session_open(w->agent, proc, next_id, s_cwd, s_model, s_sys);
        } else if (send_ok && send_kind == 2) {
            send_ok = warm_send_agy_set_model(proc, next_id, s_sid, s_model);
        } else if (send_ok && send_kind == 3) {
            send_ok = warm_send_prompt(w->agent, proc, next_id, s_sid, s_cwd,
                                       s_model, s_effort, s_prompt);
        }
        free(s_sys);
        free(s_prompt);
        if (!send_ok) {
            mcode_mutex_lock(&w->mu);
            if (w->busy && !w->req_done) {
                mcode_str_set(&w->err_text, "warm worker write failed");
                w->req_done = true;
                w->req_ok = false;
            }
            mcode_mutex_unlock(&w->mu);
        }
        yyjson_doc_free(doc);
        return;
    }

    /* 3. Server notification (streaming deltas & turn completion). */
    if (method && method[0]) {
        yyjson_val *params = yyjson_obj_get(root, "params");
        mcode_mutex_lock(&w->mu);
        if (w->busy && !w->req_done && yyjson_is_obj(params)) {
            if (w->agent == APP_AGENT_AGY && strcmp(method, "session/update") == 0) {
                const char *sid = jstr(params, "sessionId");
                if (!sid || !sid[0] || !w->active_sess[0] || strcmp(sid, w->active_sess) == 0) {
                    yyjson_val *upd = yyjson_obj_get(params, "update");
                    const char *su = jstr(upd, "sessionUpdate");
                    if (su && strcmp(su, "agent_message_chunk") == 0) {
                        yyjson_val *content = yyjson_obj_get(upd, "content");
                        const char *ct = jstr(content, "type");
                        const char *txt = jstr(content, "text");
                        if (ct && strcmp(ct, "text") == 0 && txt && txt[0] &&
                            w->resp_text.len < 64 * 1024) {
                            mcode_str_append_cstr(&w->resp_text, txt);
                        }
                    }
                }
            } else if (w->agent == APP_AGENT_CODEX) {
                const char *tid = jstr(params, "threadId");
                bool match = (!tid || !tid[0] || !w->active_sess[0] ||
                              strcmp(tid, w->active_sess) == 0);
                if (match && strcmp(method, "item/agentMessage/delta") == 0) {
                    const char *delta = jstr(params, "delta");
                    if (delta && delta[0] && w->resp_text.len < 64 * 1024) {
                        mcode_str_append_cstr(&w->resp_text, delta);
                    }
                } else if (match && strcmp(method, "item/completed") == 0) {
                    yyjson_val *item = yyjson_obj_get(params, "item");
                    const char *itype = jstr(item, "type");
                    if (itype && (strcmp(itype, "agentMessage") == 0 ||
                                  strcmp(itype, "agent_message") == 0)) {
                        const char *txt = jstr(item, "text");
                        if (txt && txt[0]) mcode_str_set(&w->resp_text, txt);
                    }
                } else if (match && strcmp(method, "turn/completed") == 0) {
                    yyjson_val *turn = yyjson_obj_get(params, "turn");
                    const char *st = jstr(turn, "status");
                    if (st && (strcmp(st, "failed") == 0 || strcmp(st, "interrupted") == 0)) {
                        yyjson_val *terr = yyjson_obj_get(turn, "error");
                        const char *emsg = jstr(terr, "message");
                        if (emsg && emsg[0]) mcode_str_set(&w->err_text, emsg);
                        w->req_ok = false;
                    } else {
                        w->req_ok = (w->resp_text.len > 0);
                    }
                    w->pending_prompt_id = 0;
                    w->req_done = true;
                    w->last_activity_mono = mcode_now_mono();
                }
            }
        }
        mcode_mutex_unlock(&w->mu);
    }

    yyjson_doc_free(doc);
}

static void on_warm_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    warm_one_shot_worker *w = (warm_one_shot_worker *)user;
    if (!w || !data || len == 0) return;

    if (is_stderr) {
        mcode_mutex_lock(&w->mu);
        if (w->err_text.len == 0) {
            char line[256] = "";
            copy_first_clean_line(data, len, line, sizeof line);
            if (line[0]) mcode_str_set(&w->err_text, line);
        }
        mcode_mutex_unlock(&w->mu);
        return;
    }

    mcode_mutex_lock(&w->mu);
    if (w->line_buf.len + len <= 256 * 1024) {
        mcode_str_append(&w->line_buf, data, len);
    }
    mcode_proc *proc = w->proc;
    if (!proc) {
        mcode_mutex_unlock(&w->mu);
        return;
    }
    for (;;) {
        const char *buf = mcode_str_cstr(&w->line_buf);
        const char *nl = memchr(buf, '\n', w->line_buf.len);
        if (!nl) break;
        size_t line_len = (size_t)(nl - buf);
        size_t consume = line_len + 1;
        char *copy = malloc(line_len + 1);
        if (copy) {
            memcpy(copy, buf, line_len);
            copy[line_len] = '\0';
        }
        size_t rem = w->line_buf.len - consume;
        if (rem > 0) memmove(w->line_buf.data, w->line_buf.data + consume, rem);
        w->line_buf.len = rem;
        if (w->line_buf.data) w->line_buf.data[rem] = '\0';
        mcode_mutex_unlock(&w->mu);

        if (copy) {
            warm_worker_handle_line(w, proc, copy, line_len);
            free(copy);
        }

        mcode_mutex_lock(&w->mu);
        proc = w->proc;
        if (!proc) break;
    }
    mcode_mutex_unlock(&w->mu);
}

static void on_warm_exit(int exit_code, bool killed, void *user) {
    (void)exit_code;
    warm_one_shot_worker *w = (warm_one_shot_worker *)user;
    if (!w) return;
    mcode_mutex_lock(&w->mu);
    w->proc_exited = true;
    if (!w->initialized && !killed) {
        w->init_failed = true;
    }
    if (w->busy && !w->req_done) {
        w->req_done = true;
        w->req_ok = false;
    }
    mcode_mutex_unlock(&w->mu);
}

mcode_one_shot_pool *mcode_one_shot_pool_create(void) {
    mcode_one_shot_pool *pool = calloc(1, sizeof *pool);
    if (!pool) return NULL;
    for (int i = 0; i < APP_AGENT_COUNT; ++i) {
        pool->workers[i].agent = (app_agent_kind)i;
        mcode_mutex_init(&pool->workers[i].mu);
        mcode_str_init(&pool->workers[i].line_buf);
        mcode_str_init(&pool->workers[i].resp_text);
        mcode_str_init(&pool->workers[i].err_text);
    }
    return pool;
}

void mcode_one_shot_pool_tick(mcode_one_shot_pool *pool) {
    if (!pool) return;
    double now = mcode_now_mono();
    for (int i = 0; i < APP_AGENT_COUNT; ++i) {
        warm_one_shot_worker *w = &pool->workers[i];
        bool evict = false;
        mcode_mutex_lock(&w->mu);
        if (w->proc && !w->busy &&
            (w->proc_exited || (now - w->last_activity_mono) > k_warm_one_shot_idle_ttl_s)) {
            evict = true;
        }
        mcode_mutex_unlock(&w->mu);
        if (evict) {
            warm_worker_reset(w, false, true);
        }
    }
}

void mcode_one_shot_pool_close_agent(mcode_one_shot_pool *pool, app_agent_kind agent) {
    if (!pool || agent < 0 || agent >= APP_AGENT_COUNT) return;
    warm_one_shot_worker *w = &pool->workers[agent];
    mcode_mutex_lock(&w->mu);
    bool is_busy = w->busy;
    mcode_mutex_unlock(&w->mu);
    if (!is_busy) {
        warm_worker_reset(w, false, false);
    }
}

void mcode_one_shot_pool_begin_shutdown(mcode_one_shot_pool *pool) {
    if (!pool) return;
    for (int i = 0; i < APP_AGENT_COUNT; ++i) {
        warm_one_shot_worker *w = &pool->workers[i];
        mcode_mutex_lock(&w->mu);
        mcode_proc *p = w->proc;
        mcode_mutex_unlock(&w->mu);
        if (p) mcode_proc_kill(p);
    }
}

void mcode_one_shot_pool_destroy(mcode_one_shot_pool *pool) {
    if (!pool) return;
    for (int i = 0; i < APP_AGENT_COUNT; ++i) {
        warm_one_shot_worker *w = &pool->workers[i];
        warm_worker_reset(w, true, false);
        mcode_str_free(&w->line_buf);
        mcode_str_free(&w->resp_text);
        mcode_str_free(&w->err_text);
        mcode_mutex_destroy(&w->mu);
    }
    if (pool->empty_cwd[0]) {
#ifdef _WIN32
        (void)_rmdir(pool->empty_cwd);
#else
        (void)rmdir(pool->empty_cwd);
#endif
    }
    free(pool);
}

static warm_one_shot_worker *warm_pool_try_start(mcode_one_shot_pool *pool, app_agent_kind agent,
                                                 const char *bin, const char *model,
                                                 const char *effort, const char *workdir,
                                                 const char *sys_prompt, const char *prompt) {
    if (!pool || !bin || !bin[0] || !prompt) return NULL;
    if (agent != APP_AGENT_AGY && agent != APP_AGENT_CODEX) return NULL;

    warm_one_shot_worker *w = &pool->workers[agent];
    mcode_mutex_lock(&w->mu);
    if (w->busy) {
        mcode_mutex_unlock(&w->mu);
        return NULL;
    }
    bool bin_changed = (w->bin[0] != '\0' && strcmp(w->bin, bin) != 0);
    bool permanently_disabled = (!bin_changed && w->init_failed);
    bool need_spawn = (w->proc == NULL || w->proc_exited || bin_changed);
    mcode_mutex_unlock(&w->mu);

    if (permanently_disabled) return NULL;

    if (need_spawn) {
        warm_worker_reset(w, false, false);
        const char *ecwd = warm_pool_ensure_empty_cwd(pool);
        const char *use_cwd = (ecwd && ecwd[0]) ? ecwd : ((workdir && workdir[0]) ? workdir : ".");

        const char *argv[12];
        int n = 0;
        if (agent == APP_AGENT_AGY) {
            argv[n++] = bin;
            argv[n++] = "acp";
            argv[n++] = "--stdio";
            argv[n++] = "--include-default-customizations=false";
            argv[n++] = "--disable-telemetry";
        } else {
            argv[n++] = bin;
            argv[n++] = "app-server";
            argv[n++] = "--listen";
            argv[n++] = "stdio://";
            argv[n++] = "-c";
            argv[n++] = "mcp_servers={}";
        }
        argv[n] = NULL;

        mcode_mutex_lock(&w->mu);
        snprintf(w->bin, sizeof w->bin, "%s", bin);
        snprintf(w->cwd, sizeof w->cwd, "%s", use_cwd);
        w->next_rpc_id = 1;
        w->pending_init_id = 1;
        w->busy = true;
        w->req_done = false;
        w->req_ok = false;
        w->last_activity_mono = mcode_now_mono();
        w->req_model = dup_or_null(model ? model : "");
        w->req_effort = dup_or_null(effort ? effort : "");
        w->req_sys_inst = (sys_prompt && sys_prompt[0]) ? dup_or_null(sys_prompt) : NULL;
        w->req_prompt = dup_or_null(prompt);
        mcode_mutex_unlock(&w->mu);

        if (agent == APP_AGENT_AGY) {
            agy_note_immediate_launch(mcode_now_mono());
        }
        mcode_proc *proc = mcode_proc_spawn(&(mcode_proc_desc){
            .argv = argv,
            .cwd = use_cwd,
            .merge_stderr = false,
            .open_stdin = true,
            .on_bytes = on_warm_bytes,
            .on_exit = on_warm_exit,
            .user = w,
        });
        if (!proc) {
            warm_worker_reset(w, true, false);
            return NULL;
        }
        mcode_mutex_lock(&w->mu);
        w->proc = proc;
        mcode_mutex_unlock(&w->mu);

        if (!warm_send_initialize(agent, proc, 1)) {
            mcode_mutex_lock(&w->mu);
            w->init_failed = true;
            mcode_mutex_unlock(&w->mu);
            warm_worker_reset(w, true, true);
            return NULL;
        }
        return w;
    }

    /* Reuse already-initialized warm worker immediately (0.01s session open). */
    mcode_mutex_lock(&w->mu);
    if (!w->proc || w->proc_exited || !w->initialized) {
        mcode_mutex_unlock(&w->mu);
        return NULL;
    }
    mcode_proc *proc = w->proc;
    w->busy = true;
    w->req_done = false;
    w->req_ok = false;
    mcode_str_clear(&w->resp_text);
    mcode_str_clear(&w->err_text);
    warm_worker_clear_req_locked(w);
    w->req_model = dup_or_null(model ? model : "");
    w->req_effort = dup_or_null(effort ? effort : "");
    w->req_sys_inst = (sys_prompt && sys_prompt[0]) ? dup_or_null(sys_prompt) : NULL;
    w->req_prompt = dup_or_null(prompt);
    int sess_id = ++w->next_rpc_id;
    w->pending_sess_id = sess_id;
    w->last_activity_mono = mcode_now_mono();
    char use_cwd[MCODE_PATH_MAX];
    snprintf(use_cwd, sizeof use_cwd, "%s", w->cwd);
    mcode_mutex_unlock(&w->mu);

    if (!warm_send_session_open(agent, proc, sess_id, use_cwd, model, sys_prompt)) {
        warm_worker_reset(w, true, false);
        return NULL;
    }
    return w;
}

static void one_shot_cleanup(one_shot_run *os) {
    if (!os) return;
    if (os->warm_worker) {
        warm_worker_reset(os->warm_worker, true, true);
        os->warm_worker = NULL;
    }
    if (os->proc) {
        int grace = (os->early_completed &&
                     (os->agent == APP_AGENT_CODEX || os->agent == APP_AGENT_CLAUDE))
            ? 0 : 150;
        mcode_proc_destroy_timeout(os->proc, grace);
        os->proc = NULL;
    }
    one_shot_spec_clear(&os->pending);
    one_shot_spec_clear(&os->warm_cold_fallback);
    os->has_warm_cold_fallback = false;
    one_shot_spec_clear(&os->fallback);
    os->has_fallback = false;
    mcode_str_free(&os->stdout_buf);
    mcode_str_free(&os->stderr_buf);
    mcode_mutex_destroy(&os->mu);
}

static size_t trim_span(const char *s, const char **out_start) {
    if (!s) {
        if (out_start) *out_start = "";
        return 0;
    }
    while (*s && isspace((unsigned char)*s)) ++s;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) --len;
    if (out_start) *out_start = s;
    return len;
}

bool mcode_agent_resolve_text_gen(const app_settings *settings,
                                  const mcode_cli_status *clis,
                                  const mcode_thread *thread,
                                  bool fallback_any_cli,
                                  app_agent_kind *out_agent,
                                  char *out_model, size_t out_model_cap,
                                  char *out_effort, size_t out_effort_cap,
                                  bool *out_explicit_model) {
    if (out_model && out_model_cap > 0) out_model[0] = '\0';
    if (out_effort && out_effort_cap > 0) out_effort[0] = '\0';
    if (out_explicit_model) *out_explicit_model = false;

    app_agent_kind dedicated = APP_AGENT_CLAUDE;
    if (settings && app_text_gen_to_agent(settings->mcode.text_gen_agent, &dedicated)) {
        if (!clis || clis->available[dedicated]) {
            if (out_agent) *out_agent = dedicated;
            const char *mstart = "";
            size_t mlen = trim_span(settings->mcode.text_gen_model, &mstart);
            if (mlen > 0) {
                if (out_model && out_model_cap > 0) {
                    snprintf(out_model, out_model_cap, "%.*s", (int)mlen, mstart);
                }
                if (out_explicit_model) *out_explicit_model = true;
            } else {
                const char *def = mcode_agent_default_model(settings, dedicated);
                if (out_model && out_model_cap > 0) {
                    snprintf(out_model, out_model_cap, "%s", def ? def : "");
                }
            }
            if (dedicated != APP_AGENT_AGY) {
                const char *estart = "";
                size_t elen = trim_span(settings->mcode.text_gen_effort, &estart);
                if (elen > 0 && out_effort && out_effort_cap > 0) {
                    snprintf(out_effort, out_effort_cap, "%.*s", (int)elen, estart);
                }
            }
            return true;
        }
    }

    app_agent_kind preferred = thread ? thread->agent
                             : (settings ? settings->mcode.default_agent : APP_AGENT_CLAUDE);
    if (preferred < 0 || preferred >= APP_AGENT_COUNT) preferred = APP_AGENT_CLAUDE;

    if (!clis || clis->available[preferred]) {
        if (out_agent) *out_agent = preferred;
        const char *m = (thread && thread->agent == preferred)
            ? mcode_agent_effective_model(thread, settings)
            : mcode_agent_default_model(settings, preferred);
        if (out_model && out_model_cap > 0) {
            snprintf(out_model, out_model_cap, "%s", m ? m : "");
        }
        return true;
    }

    if (fallback_any_cli) {
        for (int i = 0; i < APP_AGENT_COUNT; ++i) {
            app_agent_kind cand = (app_agent_kind)i;
            if (cand == preferred) continue;
            if (!clis || clis->available[cand]) {
                if (out_agent) *out_agent = cand;
                const char *m = (thread && thread->agent == cand)
                    ? mcode_agent_effective_model(thread, settings)
                    : mcode_agent_default_model(settings, cand);
                if (out_model && out_model_cap > 0) {
                    snprintf(out_model, out_model_cap, "%s", m ? m : "");
                }
                return true;
            }
        }
    }

    return false;
}

static bool effort_supported_by_option(const mcode_model_option *opt, const char *effort) {
    if (!effort || !effort[0]) return false;
    if (!opt || opt->effort_count <= 0) return true;
    for (int i = 0; i < opt->effort_count; ++i) {
        if (strcmp(opt->efforts[i], effort) == 0) return true;
    }
    return false;
}

static bool one_shot_launch_cold(one_shot_run *os, app_agent_kind agent, const char *bin,
                                 const char *resolved_model, const char *resolved_effort,
                                 const char *workdir, const char *sys_prompt, const char *prompt,
                                 const char *agy_timeout_s) {
    os->agent = agent;
    os->warm_worker = NULL;
    os->started_mono = 0.0;
    os->launch_after_mono = 0.0;
    os->scanned_stdout_len = 0;
    os->timed_out = false;
    os->finished = false;
    os->killed = false;
    os->early_completed = false;
    os->from_warm = false;
    os->exit_code = 0;

    const char *cold_wd = workdir;
    if (os->pool) {
        const char *ecwd = warm_pool_ensure_empty_cwd(os->pool);
        if (ecwd && ecwd[0]) cold_wd = ecwd;
    }

    double now = mcode_now_mono();
    double launch_at = (agent == APP_AGENT_AGY) ? agy_reserve_launch_slot(now) : now;
    if (launch_at > now) {
        os->launch_after_mono = launch_at;
        return one_shot_spec_set(&os->pending, agent, bin, resolved_model, resolved_effort,
                                 cold_wd, sys_prompt, prompt, agy_timeout_s);
    }

    os->started_mono = now;
    os->proc = spawn_one_shot_resolved(agent, bin, resolved_model, resolved_effort,
                                       cold_wd, sys_prompt, prompt, agy_timeout_s,
                                       on_one_shot_bytes, on_one_shot_exit, os);
    return os->proc != NULL;
}

static bool one_shot_launch_resolved(one_shot_run *os, app_agent_kind agent, const char *bin,
                                     const char *resolved_model, const char *resolved_effort,
                                     const char *workdir, const char *sys_prompt,
                                     const char *prompt, const char *agy_timeout_s) {
    one_shot_spec_clear(&os->warm_cold_fallback);
    os->has_warm_cold_fallback = false;

    if (os->pool && (agent == APP_AGENT_AGY || agent == APP_AGENT_CODEX)) {
        warm_one_shot_worker *w = warm_pool_try_start(os->pool, agent, bin, resolved_model,
                                                      resolved_effort, workdir,
                                                      sys_prompt, prompt);
        if (w) {
            os->agent = agent;
            os->warm_worker = w;
            os->started_mono = mcode_now_mono();
            os->launch_after_mono = 0.0;
            os->scanned_stdout_len = 0;
            os->timed_out = false;
            os->finished = false;
            os->killed = false;
            os->early_completed = false;
            os->from_warm = true;
            os->exit_code = 0;
            os->has_warm_cold_fallback = one_shot_spec_set(&os->warm_cold_fallback, agent, bin,
                                                           resolved_model, resolved_effort,
                                                           workdir, sys_prompt, prompt,
                                                           agy_timeout_s);
            return true;
        }
    }

    return one_shot_launch_cold(os, agent, bin, resolved_model, resolved_effort,
                                workdir, sys_prompt, prompt, agy_timeout_s);
}

static void one_shot_arm_chat_fallback(one_shot_run *os, app_agent_kind primary_agent,
                                       const char *primary_model, const char *primary_effort,
                                       const mcode_thread *fallback_thread,
                                       const app_settings *settings,
                                       const mcode_cli_status *status,
                                       const mcode_model_catalog *models,
                                       const char *workdir, const char *sys_prompt,
                                       const char *prompt, const char *agy_timeout_s) {
    if (!os || !status) return;
    app_agent_kind fb_agent = APP_AGENT_CLAUDE;
    const char *fb_raw_model = NULL;
    bool want_fb = false;
    if (fallback_thread) {
        fb_agent = fallback_thread->agent;
        if (fb_agent < 0 || fb_agent >= APP_AGENT_COUNT) fb_agent = APP_AGENT_CLAUDE;
        fb_raw_model = mcode_agent_effective_model(fallback_thread, settings);
        want_fb = true;
    } else if (settings && app_text_gen_to_agent(settings->mcode.text_gen_agent, &fb_agent)) {
        fb_agent = settings->mcode.default_agent;
        if (fb_agent < 0 || fb_agent >= APP_AGENT_COUNT) fb_agent = APP_AGENT_CLAUDE;
        fb_raw_model = mcode_agent_default_model(settings, fb_agent);
        want_fb = true;
    }
    if (!want_fb || !status->available[fb_agent] || !status->resolved_path[fb_agent][0]) return;

    char fb_model[APP_MODEL_NAME_MAX] = "";
    char fb_effort[APP_EFFORT_NAME_MAX] = "";
    mcode_agent_resolve_one_shot_low_effort(models, fb_agent, fb_raw_model,
                                            fb_model, sizeof fb_model,
                                            fb_effort, sizeof fb_effort);

    const char *pm = primary_model ? primary_model : "";
    const char *pe = primary_effort ? primary_effort : "";
    if (fb_agent == primary_agent &&
        strcmp(fb_model, pm) == 0 &&
        strcmp(fb_effort, pe) == 0) {
        return;
    }

    os->has_fallback = one_shot_spec_set(&os->fallback, fb_agent, status->resolved_path[fb_agent],
                                         fb_model, fb_effort, workdir, sys_prompt, prompt,
                                         agy_timeout_s);
}

static bool one_shot_try_fallback(one_shot_run *os, const char *task_label) {
    if (!os || !os->has_fallback || os->user_stopped) return false;

    if (os->warm_worker) {
        warm_worker_reset(os->warm_worker, true, true);
        os->warm_worker = NULL;
    }
    if (os->proc) {
        mcode_proc_destroy(os->proc);
        os->proc = NULL;
    }
    one_shot_spec_clear(&os->pending);
    one_shot_spec_clear(&os->warm_cold_fallback);
    os->has_warm_cold_fallback = false;
    mcode_str_clear(&os->stdout_buf);
    mcode_str_clear(&os->stderr_buf);

    one_shot_spec fb = os->fallback;
    memset(&os->fallback, 0, sizeof os->fallback);
    os->has_fallback = false;

    bool launched = one_shot_launch_resolved(os, fb.agent, fb.bin, fb.model, fb.effort,
                                             fb.workdir, fb.sys_prompt, fb.prompt, fb.agy_timeout);
    if (launched) {
        if (fb.model && fb.model[0] && fb.effort && fb.effort[0]) {
            app_log_info("Falling back to active chat model for %s: %s (%s, effort=%s)",
                         task_label, mcode_agent_label(fb.agent), fb.model, fb.effort);
        } else if (fb.model && fb.model[0]) {
            app_log_info("Falling back to active chat model for %s: %s (%s)",
                         task_label, mcode_agent_label(fb.agent), fb.model);
        } else if (fb.effort && fb.effort[0]) {
            app_log_info("Falling back to active chat model for %s: %s (effort=%s)",
                         task_label, mcode_agent_label(fb.agent), fb.effort);
        } else {
            app_log_info("Falling back to active chat model for %s: %s",
                         task_label, mcode_agent_label(fb.agent));
        }
    } else {
        os->exit_code = -1;
        os->finished = true;
        app_log_warn("Fallback %s via %s failed to start",
                     task_label, mcode_agent_label(fb.agent));
    }
    one_shot_spec_clear(&fb);
    return launched;
}

static bool one_shot_start(one_shot_run *os, app_agent_kind agent, const mcode_cli_status *status,
                           const app_settings *settings, const mcode_model_catalog *models,
                           mcode_one_shot_pool *pool,
                           const mcode_thread *fallback_thread,
                           const char *model, const char *explicit_effort, bool explicit_model,
                           const char *workdir, const char *sys_prompt, const char *prompt,
                           const char *agy_timeout_s, double timeout_s,
                           const char *task_label) {
    memset(os, 0, sizeof *os);
    os->agent = agent;
    os->pool = pool;
    os->timeout_s = timeout_s;
    mcode_str_init(&os->stdout_buf);
    mcode_str_init(&os->stderr_buf);
    mcode_mutex_init(&os->mu);

    char resolved_model[APP_MODEL_NAME_MAX] = "";
    char resolved_effort[APP_EFFORT_NAME_MAX] = "";
    if (agent == APP_AGENT_AGY) {
        if (explicit_model && model && model[0]) {
            /* Explicit AGY slugs already carry their effort tier; preserve exact selection. */
            snprintf(resolved_model, sizeof resolved_model, "%s", model);
        } else if (!mcode_agent_resolve_one_shot_fast_model(models, agent, model,
                                                            resolved_model, sizeof resolved_model,
                                                            resolved_effort, sizeof resolved_effort)) {
            mcode_agent_resolve_one_shot_low_effort(models, agent, model,
                                                    resolved_model, sizeof resolved_model,
                                                    resolved_effort, sizeof resolved_effort);
        }
    } else if (explicit_effort && explicit_effort[0]) {
        const char *in_model = model ? model : "";
        const char *lookup = in_model[0] ? in_model
            : (models && agent >= 0 && agent < APP_AGENT_COUNT
                   ? models->cli_default_model[agent] : "");
        const mcode_model_option *opt = (models && lookup[0])
            ? mcode_model_find(models, agent, lookup) : NULL;
        if (effort_supported_by_option(opt, explicit_effort)) {
            snprintf(resolved_model, sizeof resolved_model, "%s", in_model);
            snprintf(resolved_effort, sizeof resolved_effort, "%s", explicit_effort);
        } else {
            mcode_agent_resolve_one_shot_low_effort(models, agent, model,
                                                    resolved_model, sizeof resolved_model,
                                                    resolved_effort, sizeof resolved_effort);
        }
    } else if (explicit_model ||
               !mcode_agent_resolve_one_shot_fast_model(models, agent, model,
                                                        resolved_model, sizeof resolved_model,
                                                        resolved_effort, sizeof resolved_effort)) {
        mcode_agent_resolve_one_shot_low_effort(models, agent, model,
                                                resolved_model, sizeof resolved_model,
                                                resolved_effort, sizeof resolved_effort);
    }

    one_shot_arm_chat_fallback(os, agent, resolved_model, resolved_effort, fallback_thread,
                               settings, status, models, workdir, sys_prompt, prompt,
                               agy_timeout_s);

    const char *bin = (status && agent >= 0 && agent < APP_AGENT_COUNT && status->available[agent])
        ? status->resolved_path[agent] : NULL;
    if (bin && bin[0] &&
        one_shot_launch_resolved(os, agent, bin, resolved_model, resolved_effort,
                                 workdir, sys_prompt, prompt, agy_timeout_s)) {
        if (resolved_model[0]) {
            app_log_info("Requested %s from %s (%s%s)",
                         task_label, mcode_agent_label(agent), resolved_model,
                         os->warm_worker ? ", warm" : "");
        } else {
            app_log_info("Requested %s from %s%s",
                         task_label, mcode_agent_label(agent),
                         os->warm_worker ? " (warm)" : "");
        }
        return true;
    }

    if (os->has_fallback) {
        app_log_warn("%s via %s failed to start; falling back to active chat model",
                     task_label, mcode_agent_label(agent));
        if (one_shot_try_fallback(os, task_label)) {
            return true;
        }
    }

    one_shot_cleanup(os);
    return false;
}

static bool one_shot_poll_warm(one_shot_run *os) {
    warm_one_shot_worker *w = os->warm_worker;
    if (!w) return true;
    if (os->user_stopped) {
        warm_worker_reset(w, true, true);
        os->warm_worker = NULL;
        os->killed = true;
        os->finished = true;
        return true;
    }

    double now = mcode_now_mono();
    mcode_mutex_lock(&w->mu);
    bool initialized = w->initialized;
    bool init_failed = w->init_failed;
    bool proc_exited = w->proc_exited;
    bool req_done = w->req_done;
    mcode_mutex_unlock(&w->mu);

    /* If the CLI doesn't support ACP/app-server flags or fails handshake, disable warm
     * mode for this binary and seamlessly run the same request cold. */
    if (!initialized && (init_failed || proc_exited ||
                         (now - os->started_mono) > k_warm_one_shot_init_timeout_s)) {
        mcode_mutex_lock(&w->mu);
        w->init_failed = true;
        mcode_mutex_unlock(&w->mu);
        warm_worker_reset(w, true, true);
        os->warm_worker = NULL;
        if (os->has_warm_cold_fallback) {
            one_shot_spec cold = os->warm_cold_fallback;
            memset(&os->warm_cold_fallback, 0, sizeof os->warm_cold_fallback);
            os->has_warm_cold_fallback = false;
            bool started = one_shot_launch_cold(os, cold.agent, cold.bin, cold.model, cold.effort,
                                                cold.workdir, cold.sys_prompt, cold.prompt,
                                                cold.agy_timeout);
            one_shot_spec_clear(&cold);
            if (started) return false;
        }
        os->exit_code = -1;
        os->finished = true;
        return true;
    }

    if (req_done || proc_exited) {
        mcode_mutex_lock(&w->mu);
        mcode_str_set(&os->stdout_buf, mcode_str_cstr(&w->resp_text));
        mcode_str_set(&os->stderr_buf, mcode_str_cstr(&w->err_text));
        bool ok_flag = w->req_ok && !w->proc_exited;
        bool was_dead = w->proc_exited;
        w->busy = false;
        w->req_done = false;
        w->req_ok = false;
        warm_worker_clear_req_locked(w);
        mcode_str_clear(&w->resp_text);
        mcode_str_clear(&w->err_text);
        mcode_mutex_unlock(&w->mu);

        if (was_dead) {
            warm_worker_reset(w, true, false);
        }
        os->warm_worker = NULL;
        os->finished = true;
        os->exit_code = ok_flag ? 0 : 1;
        return true;
    }

    if (!os->timed_out && (now - os->started_mono) > os->timeout_s) {
        os->timed_out = true;
        warm_worker_reset(w, true, true);
        os->warm_worker = NULL;
        os->finished = true;
        os->exit_code = -1;
        return true;
    }

    return false;
}

static bool one_shot_poll(one_shot_run *os) {
    if (!os) return true;
    if (os->warm_worker) {
        return one_shot_poll_warm(os);
    }
    if (!os->proc && !os->finished) {
        if (os->killed || os->user_stopped) {
            os->finished = true;
            return true;
        }
        double now = mcode_now_mono();
        if (now < os->launch_after_mono) return false;
        os->started_mono = now;
        os->proc = spawn_one_shot_resolved(os->agent, os->pending.bin, os->pending.model,
                                           os->pending.effort, os->pending.workdir,
                                           os->pending.sys_prompt, os->pending.prompt,
                                           os->pending.agy_timeout,
                                           on_one_shot_bytes, on_one_shot_exit, os);
        one_shot_spec_clear(&os->pending);
        if (!os->proc) {
            os->exit_code = -1;
            os->finished = true;
            return true;
        }
        return false;
    }

    mcode_mutex_lock(&os->mu);
    bool finished = os->finished;
    mcode_mutex_unlock(&os->mu);

    if (!finished) {
        if (!os->timed_out && (mcode_now_mono() - os->started_mono) > os->timeout_s) {
            os->timed_out = true;
            if (os->proc) mcode_proc_stop(os->proc);
        }
        return false;
    }
    return true;
}

typedef bool (*one_shot_parse_fn)(app_agent_kind agent, const char *raw, size_t len,
                                  char *out, size_t cap);
typedef bool (*one_shot_sanitize_fn)(const char *raw, char *out, size_t cap);

static bool one_shot_poll_parsed(one_shot_run *os, one_shot_parse_fn parse_fn,
                                 one_shot_sanitize_fn sanitize_fn,
                                 const char *task_label, char *out, size_t cap, bool *out_ok) {
    if (out && cap > 0) out[0] = '\0';
    if (out_ok) *out_ok = false;
    if (!os) return true;

    /* Early return on cold streaming CLI once a complete terminal JSON event arrives,
     * avoiding 0.5-3.5s of post-response CLI teardown latency. */
    if (!os->warm_worker && os->proc && !os->user_stopped && !os->killed) {
        char *snap = NULL;
        size_t snap_len = 0;
        mcode_mutex_lock(&os->mu);
        bool fin = os->finished;
        if (!fin && os->stdout_buf.len > os->scanned_stdout_len) {
            const char *b = mcode_str_cstr(&os->stdout_buf);
            if (memchr(b + os->scanned_stdout_len, '\n',
                       os->stdout_buf.len - os->scanned_stdout_len)) {
                snap_len = os->stdout_buf.len;
                snap = malloc(snap_len + 1);
                if (snap) {
                    memcpy(snap, b, snap_len);
                    snap[snap_len] = '\0';
                    os->scanned_stdout_len = snap_len;
                }
            }
        }
        mcode_mutex_unlock(&os->mu);

        if (snap) {
            bool ready = one_shot_stdout_has_terminal_event(os->agent, snap, snap_len) &&
                         parse_fn(os->agent, snap, snap_len, out, cap);
            free(snap);
            if (ready) {
                os->early_completed = true;
                if (os->agent == APP_AGENT_CODEX || os->agent == APP_AGENT_CLAUDE) {
                    mcode_proc_kill(os->proc);
                } else {
                    mcode_proc_stop(os->proc);
                }
                if (out_ok) *out_ok = true;
                return true;
            }
        }
    }

    if (!one_shot_poll(os)) return false;

    bool ok = false;
    if (!os->killed && !os->user_stopped && os->exit_code == 0 && os->stdout_buf.len > 0) {
        if (os->from_warm && sanitize_fn) {
            ok = sanitize_fn(mcode_str_cstr(&os->stdout_buf), out, cap);
        } else {
            ok = parse_fn(os->agent, mcode_str_cstr(&os->stdout_buf), os->stdout_buf.len, out, cap);
        }
    }
    if (!ok && !os->user_stopped) {
        char reason[256] = "";
        if (os->timed_out) {
            snprintf(reason, sizeof reason, "timed out after %.0fs", os->timeout_s);
        } else if (os->from_warm) {
            if (os->stderr_buf.len > 0) {
                copy_first_clean_line(mcode_str_cstr(&os->stderr_buf), os->stderr_buf.len,
                                      reason, sizeof reason);
            } else if (os->stdout_buf.len == 0) {
                snprintf(reason, sizeof reason, "empty response");
            } else {
                snprintf(reason, sizeof reason, "unparseable response (%zu bytes)",
                         os->stdout_buf.len);
            }
        } else {
            summarize_one_shot_failure(&os->stdout_buf, &os->stderr_buf, reason, sizeof reason);
        }
        app_log_warn("%s via %s failed (exit=%d%s%s)",
                     task_label, mcode_agent_label(os->agent), os->exit_code,
                     reason[0] ? ", " : "", reason);
        if (one_shot_try_fallback(os, task_label)) {
            if (out && cap > 0) out[0] = '\0';
            return false;
        }
    }
    if (out_ok) *out_ok = ok;
    return true;
}

static void one_shot_stop(one_shot_run *os) {
    if (!os) return;
    os->user_stopped = true;
    if (os->warm_worker) {
        mcode_mutex_lock(&os->warm_worker->mu);
        mcode_proc *p = os->warm_worker->proc;
        mcode_mutex_unlock(&os->warm_worker->mu);
        if (p) mcode_proc_stop(p);
    } else if (os->proc) {
        mcode_proc_stop(os->proc);
    } else {
        os->killed = true;
        os->finished = true;
    }
}

static void one_shot_kill(one_shot_run *os) {
    if (!os) return;
    os->user_stopped = true;
    if (os->warm_worker) {
        mcode_mutex_lock(&os->warm_worker->mu);
        mcode_proc *p = os->warm_worker->proc;
        mcode_mutex_unlock(&os->warm_worker->mu);
        if (p) mcode_proc_kill(p);
    } else if (os->proc) {
        mcode_proc_kill(os->proc);
    } else {
        os->killed = true;
        os->finished = true;
    }
}

static const char k_title_sys_prompt[] =
    "Generate a concise 3 to 6 word title summarizing the provided coding request. "
    "Use ONLY the provided text; never run commands, read files, or call any tools. "
    "Reply with ONLY the title text: no quotes, no markdown, no prefixes, "
    "no explanation, and no trailing punctuation.";

static const char k_commit_sys_prompt[] =
    "Write a concise single-line git commit message summarizing the provided changes. "
    "Use ONLY the provided context; never run commands, read files, or call any tools. "
    "Match the repository's recent commit style if shown (such as conventional commits); "
    "otherwise use imperative mood (about 50 to 72 characters). "
    "Reply with ONLY the commit message line: no quotes, no code fences, no markdown, "
    "no prefixes like \"Commit message:\", no trailing period, and no explanation.";

static const char k_pr_desc_sys_prompt[] =
    "Write a clear Pull Request title and concise markdown description summarizing the provided branch changes. "
    "Use ONLY the provided context; never run commands, read files, or call any tools. "
    "Reply in this exact format with no extra commentary or outer code fences:\n"
    "TITLE: <concise imperative PR title, max 72 characters>\n"
    "BODY:\n"
    "## Summary\n"
    "- <2 to 5 concise bullet points describing what changed and why>\n"
    "\n"
    "## Verification\n"
    "- <short test/check note inferred from the changes, or omit if none>";

mcode_title_run *mcode_agent_start_title_ex(const mcode_thread *thread,
                                            const app_settings *settings,
                                            const mcode_model_catalog *models,
                                            mcode_one_shot_pool *pool,
                                            const char *prompt) {
    if (!thread || !prompt || !prompt[0]) return NULL;

    mcode_cli_status status;
    mcode_agent_detect_clis(settings, &status);

    app_agent_kind agent = thread->agent;
    char model[APP_MODEL_NAME_MAX] = "";
    char effort[APP_EFFORT_NAME_MAX] = "";
    bool explicit_model = false;
    if (!mcode_agent_resolve_text_gen(settings, &status, thread, false,
                                      &agent, model, sizeof model,
                                      effort, sizeof effort, &explicit_model)) {
        return NULL;
    }
    app_agent_kind configured_tg = APP_AGENT_CLAUDE;
    if (settings && app_text_gen_to_agent(settings->mcode.text_gen_agent, &configured_tg) &&
        configured_tg != agent) {
        app_log_warn("Configured text-generation CLI %s unavailable; falling back to %s for title",
                     mcode_agent_label(configured_tg), mcode_agent_label(agent));
    }

    /* Cap the user prompt snippet sent for title generation (UTF-8 safe). */
    size_t plen = strlen(prompt);
    if (plen > 1000) {
        plen = 1000;
        while (plen > 0 && ((unsigned char)prompt[plen] & 0xC0) == 0x80) --plen;
    }

    mcode_str title_prompt;
    mcode_str_init(&title_prompt);
    mcode_str_append_cstr(&title_prompt, k_title_sys_prompt);
    mcode_str_append_cstr(&title_prompt, "\n\nRequest:\n");
    mcode_str_append(&title_prompt, prompt, plen);

    mcode_title_run *run = calloc(1, sizeof *run);
    if (!run) {
        mcode_str_free(&title_prompt);
        return NULL;
    }
    bool started = one_shot_start(&run->os, agent, &status, settings, models, pool, thread,
                                  model, effort, explicit_model, thread->workdir,
                                  k_title_sys_prompt, mcode_str_cstr(&title_prompt), "30s", 45.0,
                                  "thread title");
    mcode_str_free(&title_prompt);
    if (!started) {
        free(run);
        return NULL;
    }
    return run;
}

mcode_title_run *mcode_agent_start_title(const mcode_thread *thread,
                                         const app_settings *settings,
                                         const mcode_model_catalog *models,
                                         const char *prompt) {
    return mcode_agent_start_title_ex(thread, settings, models, NULL, prompt);
}

bool mcode_agent_poll_title(mcode_title_run *run, char *out_title, size_t cap, bool *out_ok) {
    return one_shot_poll_parsed(run ? &run->os : NULL, mcode_agent_parse_title_response,
                                mcode_agent_sanitize_title,
                                "thread title", out_title, cap, out_ok);
}

void mcode_agent_title_stop(mcode_title_run *run) {
    if (run) one_shot_stop(&run->os);
}

void mcode_agent_title_kill(mcode_title_run *run) {
    if (run) one_shot_kill(&run->os);
}

void mcode_agent_title_destroy(mcode_title_run *run) {
    if (!run) return;
    one_shot_cleanup(&run->os);
    free(run);
}

app_agent_kind mcode_agent_title_agent(const mcode_title_run *run) {
    return run ? run->os.agent : APP_AGENT_CLAUDE;
}

/* ---- Asynchronous commit message generation ---- */

mcode_commit_msg_run *mcode_agent_start_commit_msg_ex(app_agent_kind agent,
                                                      const char *model,
                                                      const char *effort,
                                                      bool explicit_model,
                                                      const mcode_thread *fallback_thread,
                                                      const char *workdir,
                                                      const app_settings *settings,
                                                      const mcode_model_catalog *models,
                                                      mcode_one_shot_pool *pool,
                                                      const char *diff_context) {
    if (!diff_context || !diff_context[0]) return NULL;
    if (agent < 0 || agent >= APP_AGENT_COUNT) agent = APP_AGENT_CLAUDE;

    mcode_cli_status status;
    mcode_agent_detect_clis(settings, &status);

    size_t dlen = strlen(diff_context);
    if (dlen > 8192) {
        dlen = 8192;
        while (dlen > 0 && ((unsigned char)diff_context[dlen] & 0xC0) == 0x80) --dlen;
    }

    mcode_str prompt;
    mcode_str_init(&prompt);
    mcode_str_append_cstr(&prompt, k_commit_sys_prompt);
    mcode_str_append_cstr(&prompt, "\n\n");
    mcode_str_append(&prompt, diff_context, dlen);

    const char *eff_model = (model && model[0]) ? model : mcode_agent_default_model(settings, agent);

    mcode_commit_msg_run *run = calloc(1, sizeof *run);
    if (!run) {
        mcode_str_free(&prompt);
        return NULL;
    }
    bool started = one_shot_start(&run->os, agent, &status, settings, models, pool, fallback_thread,
                                  eff_model, effort, explicit_model, workdir,
                                  k_commit_sys_prompt, mcode_str_cstr(&prompt), "45s", 60.0,
                                  "commit message");
    mcode_str_free(&prompt);
    if (!started) {
        free(run);
        return NULL;
    }
    return run;
}

mcode_commit_msg_run *mcode_agent_start_commit_msg(app_agent_kind agent,
                                                   const char *model,
                                                   const char *effort,
                                                   bool explicit_model,
                                                   const mcode_thread *fallback_thread,
                                                   const char *workdir,
                                                   const app_settings *settings,
                                                   const mcode_model_catalog *models,
                                                   const char *diff_context) {
    return mcode_agent_start_commit_msg_ex(agent, model, effort, explicit_model, fallback_thread,
                                           workdir, settings, models, NULL, diff_context);
}

bool mcode_agent_poll_commit_msg(mcode_commit_msg_run *run, char *out_msg, size_t cap,
                                 bool *out_ok) {
    return one_shot_poll_parsed(run ? &run->os : NULL, mcode_agent_parse_commit_msg_response,
                                mcode_agent_sanitize_commit_msg,
                                "commit message", out_msg, cap, out_ok);
}

void mcode_agent_commit_msg_stop(mcode_commit_msg_run *run) {
    if (run) one_shot_stop(&run->os);
}

void mcode_agent_commit_msg_kill(mcode_commit_msg_run *run) {
    if (run) one_shot_kill(&run->os);
}

void mcode_agent_commit_msg_destroy(mcode_commit_msg_run *run) {
    if (!run) return;
    one_shot_cleanup(&run->os);
    free(run);
}

app_agent_kind mcode_agent_commit_msg_agent(const mcode_commit_msg_run *run) {
    return run ? run->os.agent : APP_AGENT_CLAUDE;
}

/* ---- Asynchronous PR title & description generation ---- */

static bool sanitize_pr_desc_packed(const char *raw, char *out, size_t cap) {
    if (!out || cap < 8) return false;
    char title[160] = "";
    char body[2048] = "";
    if (!mcode_agent_sanitize_pr_desc(raw, title, sizeof title, body, sizeof body)) {
        return false;
    }
    int n = snprintf(out, cap, "%s\x1f%s", title, body);
    return n > 0;
}

static bool parse_pr_desc_packed(app_agent_kind agent, const char *raw, size_t len,
                                 char *out, size_t cap) {
    if (!out || cap < 8) return false;
    char title[160] = "";
    char body[2048] = "";
    if (!mcode_agent_parse_pr_desc_response(agent, raw, len, title, sizeof title,
                                            body, sizeof body)) {
        return false;
    }
    int n = snprintf(out, cap, "%s\x1f%s", title, body);
    return n > 0;
}

mcode_pr_desc_run *mcode_agent_start_pr_desc_ex(app_agent_kind agent,
                                                const char *model,
                                                const char *effort,
                                                bool explicit_model,
                                                const mcode_thread *fallback_thread,
                                                const char *workdir,
                                                const app_settings *settings,
                                                const mcode_model_catalog *models,
                                                mcode_one_shot_pool *pool,
                                                const char *pr_context) {
    if (!pr_context || !pr_context[0]) return NULL;
    if (agent < 0 || agent >= APP_AGENT_COUNT) agent = APP_AGENT_CLAUDE;

    mcode_cli_status status;
    mcode_agent_detect_clis(settings, &status);

    size_t plen = strlen(pr_context);
    if (plen > 10240) {
        plen = 10240;
        while (plen > 0 && ((unsigned char)pr_context[plen] & 0xC0) == 0x80) --plen;
    }

    mcode_str prompt;
    mcode_str_init(&prompt);
    mcode_str_append_cstr(&prompt, k_pr_desc_sys_prompt);
    mcode_str_append_cstr(&prompt, "\n\n");
    mcode_str_append(&prompt, pr_context, plen);

    const char *eff_model = (model && model[0]) ? model : mcode_agent_default_model(settings, agent);

    mcode_pr_desc_run *run = calloc(1, sizeof *run);
    if (!run) {
        mcode_str_free(&prompt);
        return NULL;
    }
    bool started = one_shot_start(&run->os, agent, &status, settings, models, pool, fallback_thread,
                                  eff_model, effort, explicit_model, workdir,
                                  k_pr_desc_sys_prompt, mcode_str_cstr(&prompt), "60s", 75.0,
                                  "PR description");
    mcode_str_free(&prompt);
    if (!started) {
        free(run);
        return NULL;
    }
    return run;
}

mcode_pr_desc_run *mcode_agent_start_pr_desc(app_agent_kind agent,
                                             const char *model,
                                             const char *effort,
                                             bool explicit_model,
                                             const mcode_thread *fallback_thread,
                                             const char *workdir,
                                             const app_settings *settings,
                                             const mcode_model_catalog *models,
                                             const char *pr_context) {
    return mcode_agent_start_pr_desc_ex(agent, model, effort, explicit_model, fallback_thread,
                                        workdir, settings, models, NULL, pr_context);
}

bool mcode_agent_poll_pr_desc(mcode_pr_desc_run *run,
                              char *title_out, size_t title_cap,
                              char *body_out, size_t body_cap,
                              bool *out_ok) {
    if (title_out && title_cap > 0) title_out[0] = '\0';
    if (body_out && body_cap > 0) body_out[0] = '\0';
    if (out_ok) *out_ok = false;
    if (!run) return true;

    enum { PACKED_CAP = 2304 };
    char *packed = malloc(PACKED_CAP);
    if (!packed) return false;
    packed[0] = '\0';
    bool ok = false;
    bool done = one_shot_poll_parsed(&run->os, parse_pr_desc_packed, sanitize_pr_desc_packed,
                                     "PR description", packed, PACKED_CAP, &ok);
    if (done && ok) {
        char *sep = strchr(packed, '\x1f');
        if (sep) {
            *sep = '\0';
            if (title_out && title_cap > 0) mcode_utf8_copy(title_out, title_cap, packed);
            if (body_out && body_cap > 0) mcode_utf8_copy(body_out, body_cap, sep + 1);
        } else {
            if (title_out && title_cap > 0) mcode_utf8_copy(title_out, title_cap, packed);
        }
        if (out_ok) *out_ok = (title_out && title_out[0] != '\0');
    }
    free(packed);
    return done;
}

void mcode_agent_pr_desc_stop(mcode_pr_desc_run *run) {
    if (run) one_shot_stop(&run->os);
}

void mcode_agent_pr_desc_kill(mcode_pr_desc_run *run) {
    if (run) one_shot_kill(&run->os);
}

void mcode_agent_pr_desc_destroy(mcode_pr_desc_run *run) {
    if (!run) return;
    one_shot_cleanup(&run->os);
    free(run);
}

app_agent_kind mcode_agent_pr_desc_agent(const mcode_pr_desc_run *run) {
    return run ? run->os.agent : APP_AGENT_CLAUDE;
}

void mcode_agent_parse_line_for_test(app_agent_kind agent, mcode_thread *thread,
                                     mcode_turn *turn, const char *line, bool is_stderr) {
    mcode_agent_run run;
    memset(&run, 0, sizeof run);
    run.agent = agent;
    if (agent == APP_AGENT_CLAUDE) run.proto = AGENT_PROTO_CLAUDE_CTL;
    else if (agent == APP_AGENT_CODEX) run.proto = AGENT_PROTO_CODEX_RPC;
    else run.proto = AGENT_PROTO_AGY_ACP;
    run.rpc_prompt_sent = true;
    mcode_str_init(&run.out_line);
    mcode_str_init(&run.err_line);
    mcode_str_init(&run.stderr_tail);
    mcode_mutex_init(&run.mu);
    mcode_cond_init(&run.write_cond);

    handle_line(&run, line, is_stderr);

    agent_ev *cur = run.head;
    while (cur) {
        agent_ev *next = cur->next;
        apply_event(thread, turn, NULL, NULL, cur);
        ev_free(cur);
        cur = next;
    }
    approval_queue_clear_locked(&run);
    free(run.question_payload_json);
    mcode_str_free(&run.out_line);
    mcode_str_free(&run.err_line);
    mcode_str_free(&run.stderr_tail);
    mcode_cond_destroy(&run.write_cond);
    mcode_mutex_destroy(&run.mu);
}
