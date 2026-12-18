#ifndef MCODE_REMOTE_PROTO_H
#define MCODE_REMOTE_PROTO_H

#include "mcode_files.h"
#include "mcode_git.h"
#include "mcode_types.h"
#include <yyjson.h>
#include <stdbool.h>
#include <stddef.h>

/* Current OS tag for relay worker metadata ("macos", "windows", "linux"). */
const char *mcode_remote_os_tag(void);

/* Local machine hostname (fallback "mcode-host"). */
void mcode_remote_hostname(char *out, size_t cap);

/* Format namespaced local mirror IDs ("rem:<worker_id>:<remote_id>"). */
void mcode_remote_make_local_id(const char *worker_id, const char *remote_id,
                                char *out, size_t cap);

/* Serialize a project summary object into `doc`. */
yyjson_mut_val *mcode_remote_json_project(yyjson_mut_doc *doc, const mcode_project *p);

/* Append project quick actions & agent override fields into `obj`. */
void mcode_remote_json_project_config(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                                      const mcode_project *p);

/* Apply project quick actions & agent override fields present in `obj` into `dst`. */
void mcode_remote_apply_project_config(mcode_project *dst, yyjson_val *obj);

/* Serialize a thread header (metadata + live running/approval/question flags). */
yyjson_mut_val *mcode_remote_json_thread_header(yyjson_mut_doc *doc, const mcode_thread *t);

/* Serialize a full thread snapshot (header + turns + blocks + plan + approval + question). */
yyjson_mut_val *mcode_remote_json_thread_full(yyjson_mut_doc *doc, const mcode_thread *t);

/* Serialize pending question answers (for client -> worker turn.question). */
yyjson_mut_val *mcode_remote_json_question_answers(yyjson_mut_doc *doc,
                                                   const mcode_pending_question *pq);

/* Apply received project JSON into a local mirror `mcode_project`. */
void mcode_remote_apply_project(mcode_project *dst, yyjson_val *obj,
                                const char *worker_id, const char *worker_name);

/* Apply received thread header JSON into a local mirror `mcode_thread`
 * (preserves existing hydrated turns & UI draft/scroll state). */
void mcode_remote_apply_thread_header(mcode_thread *dst, yyjson_val *obj,
                                      const char *worker_id, const char *worker_name);

/* Apply full thread snapshot JSON (turns, blocks, plan, approval, question, queue/steer) into `dst`. */
void mcode_remote_apply_thread_full_ex(mcode_thread *dst, yyjson_val *obj,
                                       const char *worker_id, const char *worker_name,
                                       bool apply_queue);
void mcode_remote_apply_thread_full(mcode_thread *dst, yyjson_val *obj,
                                    const char *worker_id, const char *worker_name);

/* Apply client-submitted question answers into a worker's `pending_question`. */
void mcode_remote_apply_question_answers(mcode_pending_question *pq, yyjson_val *answers_arr);

/* Workspace (Git & File Explorer) JSON codecs */
yyjson_mut_val *mcode_remote_json_diff_file(yyjson_mut_doc *doc, const mcode_diff_file *f);
bool mcode_remote_parse_diff_file(yyjson_val *obj, mcode_diff_file *out);

yyjson_mut_val *mcode_remote_json_sync_status(yyjson_mut_doc *doc, const mcode_git_sync_status *st);
void mcode_remote_parse_sync_status(yyjson_val *obj, mcode_git_sync_status *out);

yyjson_mut_val *mcode_remote_json_dir_entries(yyjson_mut_doc *doc,
                                             const mcode_dir_entry *entries, int count);
int mcode_remote_parse_dir_entries(yyjson_val *arr, mcode_dir_entry **out_entries);

yyjson_mut_val *mcode_remote_json_git_branch(yyjson_mut_doc *doc, const mcode_git_branch *b);
bool mcode_remote_parse_git_branch(yyjson_val *obj, mcode_git_branch *out);

yyjson_mut_val *mcode_remote_json_git_stash(yyjson_mut_doc *doc, const mcode_git_stash_entry *s);
bool mcode_remote_parse_git_stash(yyjson_val *obj, mcode_git_stash_entry *out);

yyjson_mut_val *mcode_remote_json_git_commit(yyjson_mut_doc *doc, const mcode_git_commit *c);
bool mcode_remote_parse_git_commit(yyjson_val *obj, mcode_git_commit *out);

yyjson_mut_val *mcode_remote_json_git_worktree(yyjson_mut_doc *doc, const mcode_git_worktree *w);
bool mcode_remote_parse_git_worktree(yyjson_val *obj, mcode_git_worktree *out);

yyjson_mut_val *mcode_remote_json_search_hit(yyjson_mut_doc *doc, const mcode_search_hit *h);
bool mcode_remote_parse_search_hit(yyjson_val *obj, mcode_search_hit *out);

const char *mcode_remote_git_op_name(mcode_git_op_kind kind);
mcode_git_op_kind mcode_remote_git_op_from_name(const char *name);

/* General Base64 helpers for binary remote payloads (e.g. remote PTY I/O).
 * Caller frees the returned buffer. Decode returns NULL on invalid input or > max_out. */
char *mcode_b64_encode_alloc(const uint8_t *raw, size_t raw_len, size_t *out_len);
uint8_t *mcode_b64_decode_alloc(const char *b64, size_t b64_len, size_t max_out, size_t *out_len);

/* Cross-OS Antigravity (go-keyring `gemini`/`antigravity`) credential helpers.
 * Wire format is canonical "go-keyring-base64:<base64>" (or "go-keyring-encoded:<hex>"). */
bool mcode_agy_cred_decode(const char *encoded, uint8_t *out, size_t out_cap, size_t *out_len);
bool mcode_agy_cred_encode(const uint8_t *raw, size_t raw_len, char *out, size_t out_cap);
bool mcode_agy_keyring_read(char *out_encoded, size_t cap, char *err, size_t err_cap);
bool mcode_agy_keyring_write(const char *encoded, char *err, size_t err_cap);

#endif /* MCODE_REMOTE_PROTO_H */
