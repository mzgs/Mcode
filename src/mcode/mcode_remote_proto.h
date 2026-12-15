#ifndef MCODE_REMOTE_PROTO_H
#define MCODE_REMOTE_PROTO_H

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

/* Apply full thread snapshot JSON (turns, blocks, plan, approval, question) into `dst`. */
void mcode_remote_apply_thread_full(mcode_thread *dst, yyjson_val *obj,
                                    const char *worker_id, const char *worker_name);

/* Apply client-submitted question answers into a worker's `pending_question`. */
void mcode_remote_apply_question_answers(mcode_pending_question *pq, yyjson_val *answers_arr);

#endif /* MCODE_REMOTE_PROTO_H */
