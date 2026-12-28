#ifndef MCODE_AGENT_H
#define MCODE_AGENT_H

#include "mcode_types.h"
#include "settings.h"
#include <stdbool.h>

typedef struct mcode_agent_run mcode_agent_run;
typedef struct mcode_title_run mcode_title_run;
typedef struct mcode_commit_msg_run mcode_commit_msg_run;
typedef struct mcode_pr_desc_run mcode_pr_desc_run;
typedef struct mcode_one_shot_pool mcode_one_shot_pool;

typedef struct {
    bool available[APP_AGENT_COUNT];
    char resolved_path[APP_AGENT_COUNT][APP_CLI_PATH_MAX];
} mcode_cli_status;

enum {
    MCODE_MAX_MODELS_PER_AGENT = 64,
    MCODE_MAX_EFFORTS_PER_MODEL = 8,
};

typedef struct {
    char id[APP_MODEL_NAME_MAX];
    char label[96];
    char detail[160];
    char default_effort[24];
    char efforts[MCODE_MAX_EFFORTS_PER_MODEL][24];
    int effort_count;
    bool supports_fast;
    char fast_desc[96];
    int64_t context_window;
} mcode_model_option;

typedef struct mcode_model_fetch mcode_model_fetch;
typedef struct mcode_usage_fetch mcode_usage_fetch;
typedef struct mcode_reset_consume mcode_reset_consume;
typedef struct mcode_simple_fetch mcode_simple_fetch;
typedef struct mcode_claude_limits_fetch mcode_claude_limits_fetch;
typedef struct mcode_claude_scan mcode_claude_scan;

typedef enum {
    MCODE_RESET_OUTCOME_NONE = 0,
    MCODE_RESET_OUTCOME_RESET,
    MCODE_RESET_OUTCOME_NOTHING_TO_RESET,
    MCODE_RESET_OUTCOME_NO_CREDIT,
    MCODE_RESET_OUTCOME_ALREADY_REDEEMED,
    MCODE_RESET_OUTCOME_ERROR,
} mcode_reset_credit_outcome;

typedef struct {
    mcode_provider_quota quotas[APP_AGENT_COUNT];
    mcode_usage_fetch *codex_fetch;
    mcode_reset_consume *codex_reset;
    mcode_simple_fetch *agy_fetch;
    mcode_simple_fetch *claude_fetch;
    mcode_claude_limits_fetch *claude_limits_fetch;
    mcode_claude_scan *claude_scan;
    bool agy_refresh_pending;
    double agy_launch_after_mono;
    bool codex_reset_done;
    mcode_reset_credit_outcome codex_reset_outcome;
    char codex_reset_error[160];
} mcode_usage_tracker;

typedef struct {
    mcode_model_option items[APP_AGENT_COUNT][MCODE_MAX_MODELS_PER_AGENT];
    int count[APP_AGENT_COUNT];
    char cli_default_model[APP_AGENT_COUNT][APP_MODEL_NAME_MAX];
    char cli_default_effort[APP_AGENT_COUNT][24];
    bool cli_default_fast[APP_AGENT_COUNT];
    bool loading_agy;
    bool loaded_agy;
    mcode_model_fetch *agy_fetch;
    bool loading_claude;
    bool loaded_claude;
    mcode_model_fetch *claude_fetch;
    bool loaded_codex;
} mcode_model_catalog;

enum {
    MCODE_CMD_NAME_MAX = 96,
    MCODE_CMD_DESC_MAX = 200,
    MCODE_CMD_HINT_MAX = 96,
    MCODE_MAX_PROVIDER_COMMANDS = 512,
};

typedef struct {
    char cmd[MCODE_CMD_NAME_MAX];      /* leading '/', e.g. "/compact", "/goal", "/code-review" */
    char desc[MCODE_CMD_DESC_MAX];     /* concise single-line description from provider */
    char arg_hint[MCODE_CMD_HINT_MAX]; /* optional argument hint from provider */
    char skill_path[MCODE_PATH_MAX];   /* SKILL.md path, empty for ordinary commands */
} mcode_provider_cmd;

enum {
    MCODE_SKILLS_SHARED, MCODE_SKILLS_CODEX, MCODE_SKILLS_CLAUDE, MCODE_SKILLS_GEMINI,
    MCODE_SKILLS_COUNT
};

int mcode_agent_list_local_skills(int source, const char *workdir, const char *home,
                                  mcode_provider_cmd *out, int max_out);

bool mcode_agent_is_local_skill(int source, const char *workdir, const char *path);
bool mcode_agent_delete_skill(int source, const char *workdir, const char *path, char *err, size_t err_cap);

typedef struct mcode_cmd_fetch mcode_cmd_fetch;

typedef struct {
    mcode_provider_cmd *items[APP_AGENT_COUNT];
    int count[APP_AGENT_COUNT];
    char workdir[APP_AGENT_COUNT][MCODE_PATH_MAX];
    bool loaded[APP_AGENT_COUNT];
    bool loading[APP_AGENT_COUNT];
    double retry_after[APP_AGENT_COUNT];
    bool launch_pending[APP_AGENT_COUNT];
    double launch_after_mono[APP_AGENT_COUNT];
    char pending_cwd[APP_AGENT_COUNT][MCODE_PATH_MAX];
    mcode_cmd_fetch *fetch[APP_AGENT_COUNT];
} mcode_command_catalog;

/* Detect installed CLI binaries for Claude Code, Codex, and Antigravity CLI. */
void mcode_agent_detect_clis(const app_settings *settings, mcode_cli_status *out);

/* Live provider slash command catalog fetched once per (agent, workdir) from each CLI:
 * Claude Code `control_request: initialize` (`commands`), Antigravity CLI `agy acp`
 * (`available_commands_update`), and Codex built-in RPC/mode commands + `skills/list`. */
void mcode_command_catalog_init(mcode_command_catalog *cat);
void mcode_command_catalog_ensure(mcode_command_catalog *cat, const mcode_cli_status *clis,
                                  app_agent_kind agent, const char *workdir);
void mcode_command_catalog_refresh(mcode_command_catalog *cat, const mcode_cli_status *clis,
                                   app_agent_kind agent, const char *workdir);
void mcode_command_catalog_forget_skill(mcode_command_catalog *cat, int source, const char *path);
void mcode_command_catalog_invalidate(mcode_command_catalog *cat, app_agent_kind agent);
bool mcode_command_catalog_poll(mcode_command_catalog *cat, const mcode_cli_status *clis);
bool mcode_command_catalog_is_loading(const mcode_command_catalog *cat);
void mcode_command_catalog_set(mcode_command_catalog *cat, app_agent_kind agent,
                               const char *workdir,
                               const mcode_provider_cmd *cmds, int count);
void mcode_command_catalog_begin_shutdown(mcode_command_catalog *cat);
void mcode_command_catalog_free(mcode_command_catalog *cat);

/* Populate Codex's built-in slash commands (returns count written). */
int mcode_agent_codex_builtin_commands(mcode_provider_cmd *out, int max_out);
/* True if `prompt` invokes a Codex app-server RPC command (/review, /compact, /goal,
 * /shell, /mcp) that executes as its own RPC rather than `turn/steer` text input. */
bool mcode_agent_is_codex_rpc_command(const char *prompt);

/* Initialize / refresh / poll / free the per-agent model catalog.
 * Loads Claude presets, Codex local models cache (~/.codex/models_cache.json),
 * and optionally spawns `agy models` asynchronously when Antigravity CLI is available. */
void mcode_model_catalog_init(mcode_model_catalog *cat);
void mcode_model_catalog_refresh(mcode_model_catalog *cat, const mcode_cli_status *clis);
bool mcode_model_catalog_poll(mcode_model_catalog *cat);
void mcode_model_catalog_begin_shutdown(mcode_model_catalog *cat);
void mcode_model_catalog_free(mcode_model_catalog *cat);

/* Last selected model persisted for `agent` (empty string for auto-select). */
const char *mcode_agent_default_model(const app_settings *settings, app_agent_kind agent);
/* Last selected reasoning effort persisted for `agent` (empty string for auto). */
const char *mcode_agent_default_effort(const app_settings *settings, app_agent_kind agent);
/* Effective model passed to the CLI (thread override, else persisted selection, else ""). */
const char *mcode_agent_effective_model(const mcode_thread *thread, const app_settings *settings);
/* Human-readable display name for `model_id` (falls back to `model_id` or "Auto"). */
const char *mcode_model_display_label(const mcode_model_catalog *cat, app_agent_kind agent,
                                      const char *model_id);
/* Human-readable label for a reasoning effort slug (e.g. "high" -> "High", "xhigh" -> "XHigh"). */
const char *mcode_effort_display_label(const char *effort);
/* Find a catalog model entry by ID, or NULL if not found. */
const mcode_model_option *mcode_model_find(const mcode_model_catalog *cat, app_agent_kind agent,
                                           const char *model_id);
/* Format the active model's display name and muted effort/tier tag for the chat box.
 * Examples: ("GPT-6.2 Sol", "High"), ("Gemini 4 Neon", "High"), ("Claude Opus", "High"). */
void mcode_model_format_display(const mcode_model_catalog *cat, const mcode_thread *thread,
                                const app_settings *settings,
                                char *name_out, size_t name_cap,
                                char *effort_out, size_t effort_cap);
/* Whether the thread's currently active model supports Fast vs Standard speed tiers.
 * If out_desc is non-NULL, writes the tier description (e.g. "2x speed, increased usage") or "". */
bool mcode_model_supports_fast(const mcode_model_catalog *cat, const mcode_thread *thread,
                               const app_settings *settings, const char **out_desc);
/* Resolved fast-mode state for `thread` (explicit override, else CLI default). */
bool mcode_thread_is_fast_mode(const mcode_model_catalog *cat, const mcode_thread *thread);
/* Effective model context window in tokens (0 if unknown). */
int64_t mcode_model_context_window(const mcode_model_catalog *cat, const mcode_thread *thread,
                                   const app_settings *settings);

/* Live provider quota / account usage tracker (asynchronous Codex app-server RPC,
 * Antigravity `agy -p /usage --output-format json`, Claude `claude auth status` +
 * local session logs, plus real-time rate-limit events from active streams). */
void mcode_usage_tracker_init(mcode_usage_tracker *tracker);
void mcode_usage_tracker_refresh(mcode_usage_tracker *tracker, const mcode_cli_status *clis);
void mcode_usage_tracker_refresh_agent(mcode_usage_tracker *tracker, const mcode_cli_status *clis,
                                       app_agent_kind agent);
bool mcode_usage_tracker_is_loading(const mcode_usage_tracker *tracker);
bool mcode_usage_tracker_is_resetting_codex(const mcode_usage_tracker *tracker);
bool mcode_usage_tracker_consume_codex_reset(mcode_usage_tracker *tracker,
                                             const mcode_cli_status *clis,
                                             const char *credit_id);
bool mcode_usage_tracker_take_codex_reset_result(mcode_usage_tracker *tracker,
                                                 mcode_reset_credit_outcome *out_outcome,
                                                 char *err_out, size_t err_cap);
bool mcode_usage_tracker_poll(mcode_usage_tracker *tracker, const mcode_cli_status *clis);
void mcode_usage_tracker_begin_shutdown(mcode_usage_tracker *tracker);
void mcode_usage_tracker_free(mcode_usage_tracker *tracker);

/* Pure parsers exposed for unit tests. */
bool mcode_agent_parse_codex_rate_limits_json(const char *json, size_t len,
                                              mcode_provider_quota *out);
mcode_reset_credit_outcome mcode_agent_parse_codex_reset_consume_json(const char *json, size_t len,
                                                                      char *err_out, size_t err_cap);
bool mcode_agent_parse_agy_usage_json(const char *json, size_t len,
                                      mcode_provider_quota *out);
bool mcode_agent_parse_claude_auth_json(const char *json, size_t len,
                                        mcode_provider_quota *out);
bool mcode_agent_parse_claude_usage_json(const char *json, size_t len,
                                         mcode_provider_quota *out);
int mcode_agent_parse_claude_models_json(const char *json, size_t len,
                                         mcode_model_option *out, int max_out,
                                         char *default_model_out, size_t default_model_cap);
int mcode_agent_parse_codex_models_json(const char *json, size_t len,
                                        mcode_model_option *out, int max_out);
int mcode_agent_parse_agy_models_text(const char *text,
                                      mcode_model_option *out, int max_out);
void mcode_agent_parse_codex_config_toml(const char *toml,
                                         char *model_out, size_t model_cap,
                                         char *effort_out, size_t effort_cap,
                                         bool *fast_out);
void mcode_agent_parse_claude_settings_json(const char *json, size_t len,
                                            char *model_out, size_t model_cap,
                                            char *effort_out, size_t effort_cap);
int mcode_agent_parse_claude_commands_json(const char *json, size_t len,
                                           mcode_provider_cmd *out, int max_out);
int mcode_agent_parse_codex_skills_json(const char *json, size_t len,
                                        mcode_provider_cmd *out, int max_out);
int mcode_agent_parse_agy_commands_json(const char *json, size_t len,
                                        mcode_provider_cmd *out, int max_out);
int mcode_agent_format_codex_mcp_overrides(const char *json, size_t len,
                                           char **out_overrides, int max_out);
char *mcode_agent_build_acp_mcp_servers_json(const char *json, size_t len);

/* Human-readable display name & short badge for an agent kind. */
const char *mcode_agent_label(app_agent_kind kind);
const char *mcode_agent_short_label(app_agent_kind kind);
const char *mcode_agent_icon(app_agent_kind kind);

/* Start a streaming turn for `thread` using the configured CLI adapter.
 * Appends a new running mcode_turn to `thread` and returns its live run handle. */
mcode_agent_run *mcode_agent_start_ex(mcode_thread *thread, const app_settings *settings,
                                      const mcode_project *project,
                                      const mcode_command_catalog *commands,
                                      const char *prompt,
                                      const char *const *images, int image_count,
                                      char *err, size_t err_cap);

/* Like mcode_agent_start_ex, but runs optional pre-turn Git checkpoint capture and
 * subprocess spawn on a background thread so the UI shows the sent turn immediately. */
mcode_agent_run *mcode_agent_start_async(mcode_thread *thread, const app_settings *settings,
                                         const mcode_project *project,
                                         const mcode_command_catalog *commands,
                                         const char *prompt,
                                         const char *const *images, int image_count,
                                         bool capture_git_checkpoint,
                                         char *err, size_t err_cap);

/* Poll queued streaming events from `run` into `thread` on the UI thread.
 * Returns true if any new state arrived (or the run completed).
 * If `usage` or `commands` is non-NULL, live provider rate-limit / command events are merged into it.
 * When *out_finished is set to true, caller should call mcode_agent_destroy(run)
 * and clear thread->active_run. */
bool mcode_agent_poll(mcode_agent_run *run, mcode_thread *thread,
                      mcode_usage_tracker *usage, mcode_command_catalog *commands,
                      bool *out_finished);

/* Request stopping an active agent run. */
void mcode_agent_stop(mcode_agent_run *run);

typedef enum {
    MCODE_STEER_FAILED = 0,
    MCODE_STEER_INJECTED,     /* Delivered live into the active turn */
    MCODE_STEER_INTERRUPTING, /* Gracefully interrupting active turn so caller runs steer next */
} mcode_steer_result;

/* Steer an active agent run with a mid-turn redirection message.
 * - Codex RPC (`turn/steer`), Claude CTL (live `stream-json` `user` frame with
 *   `priority: "next"`), and Antigravity ACP (live `session/prompt`): inject live
 *   into the active turn without canceling (falling back to next turn if rejected,
 *   unstarted before exit, or blocked on an approval prompt). */
mcode_steer_result mcode_agent_steer(mcode_agent_run *run, mcode_thread *thread,
                                     const mcode_command_catalog *commands,
                                     const char *message,
                                     const char *const *images, int image_count);

/* True if `run` supports injecting steer messages live into the current turn without interrupting. */
bool mcode_agent_supports_live_steer(const mcode_agent_run *run);

/* Respond to the active interactive tool approval prompt (if any) and clear it on `thread`. */
bool mcode_agent_respond_approval(mcode_agent_run *run, mcode_thread *thread,
                                  mcode_approval_decision decision);

/* Respond to the active interactive user-input question (Codex requestUserInput /
 * Claude AskUserQuestion). Pass submit=false to dismiss cleanly. */
bool mcode_agent_respond_question(mcode_agent_run *run, mcode_thread *thread, bool submit);

/* Format selected options / custom answers from a pending question as plain text
 * (used when submitting non-blocking async questions via steer or follow-up turn). */
bool mcode_question_format_answers(const mcode_pending_question *pq, mcode_str *out);

/* Destroy an agent run (stops and joins background thread if still active). */
void mcode_agent_destroy(mcode_agent_run *run);

/* Destroy an agent run with an explicit graceful-SIGTERM wait budget in ms (0 = immediate SIGKILL). */
void mcode_agent_destroy_timeout(mcode_agent_run *run, int grace_ms);

/* Reusable warm worker pool for fast one-shot title & commit-message generation
 * (keeps AGY ACP / Codex app-server warm with fresh sessions per request and auto-evicts when idle). */
mcode_one_shot_pool *mcode_one_shot_pool_create(void);
void mcode_one_shot_pool_tick(mcode_one_shot_pool *pool);
void mcode_one_shot_pool_close_agent(mcode_one_shot_pool *pool, app_agent_kind agent);
void mcode_one_shot_pool_begin_shutdown(mcode_one_shot_pool *pool);
void mcode_one_shot_pool_destroy(mcode_one_shot_pool *pool);

/* Start an asynchronous one-shot title generation request using the configured
 * background text-generation provider/model (or `thread->agent` when unset).
 * If the selected model fails, automatically falls back once to `thread`'s active
 * chat model at low effort when distinct and available.
 * Returns a handle owned by the caller (stored on `thread->title_run`), or NULL. */
mcode_title_run *mcode_agent_start_title(const mcode_thread *thread,
                                         const app_settings *settings,
                                         const mcode_model_catalog *models,
                                         const char *prompt);
mcode_title_run *mcode_agent_start_title_ex(const mcode_thread *thread,
                                            const app_settings *settings,
                                            const mcode_model_catalog *models,
                                            mcode_one_shot_pool *pool,
                                            const char *prompt);

/* Poll an active title request. Returns true once finished; if a valid title
 * was extracted, writes it to `out_title` and sets `*out_ok = true`. */
bool mcode_agent_poll_title(mcode_title_run *run, char *out_title, size_t cap, bool *out_ok);

/* Non-blocking request to stop a pending title generation subprocess. */
void mcode_agent_title_stop(mcode_title_run *run);

/* Non-blocking immediate SIGKILL for a disposable title generation subprocess (used on shutdown). */
void mcode_agent_title_kill(mcode_title_run *run);

/* Destroy a title request (stops and joins background process if still running). */
void mcode_agent_title_destroy(mcode_title_run *run);
app_agent_kind mcode_agent_title_agent(const mcode_title_run *run);

/* Pure helpers exposed for unit tests:
 * Extract and sanitize a thread title from provider CLI output. */
bool mcode_agent_sanitize_title(const char *raw, char *out, size_t cap);
bool mcode_agent_parse_title_response(app_agent_kind agent, const char *raw, size_t len,
                                      char *out, size_t cap);

/* Asynchronous one-shot commit message generation from a git diff/status context.
 * When `fallback_thread` (or settings' default agent) resolves to a distinct,
 * available low-effort chat model, failure automatically falls back once to it. */
mcode_commit_msg_run *mcode_agent_start_commit_msg(app_agent_kind agent,
                                                   const char *model,
                                                   const char *effort,
                                                   bool explicit_model,
                                                   const mcode_thread *fallback_thread,
                                                   const char *workdir,
                                                   const app_settings *settings,
                                                   const mcode_model_catalog *models,
                                                   const char *diff_context);
mcode_commit_msg_run *mcode_agent_start_commit_msg_ex(app_agent_kind agent,
                                                      const char *model,
                                                      const char *effort,
                                                      bool explicit_model,
                                                      const mcode_thread *fallback_thread,
                                                      const char *workdir,
                                                      const app_settings *settings,
                                                      const mcode_model_catalog *models,
                                                      mcode_one_shot_pool *pool,
                                                      const char *diff_context);
bool mcode_agent_poll_commit_msg(mcode_commit_msg_run *run, char *out_msg, size_t cap,
                                 bool *out_ok);
void mcode_agent_commit_msg_stop(mcode_commit_msg_run *run);
void mcode_agent_commit_msg_kill(mcode_commit_msg_run *run);
void mcode_agent_commit_msg_destroy(mcode_commit_msg_run *run);
app_agent_kind mcode_agent_commit_msg_agent(const mcode_commit_msg_run *run);

/* Asynchronous one-shot Pull Request title & description generation from branch/diff context. */
mcode_pr_desc_run *mcode_agent_start_pr_desc(app_agent_kind agent,
                                             const char *model,
                                             const char *effort,
                                             bool explicit_model,
                                             const mcode_thread *fallback_thread,
                                             const char *workdir,
                                             const app_settings *settings,
                                             const mcode_model_catalog *models,
                                             const char *pr_context);
mcode_pr_desc_run *mcode_agent_start_pr_desc_ex(app_agent_kind agent,
                                                const char *model,
                                                const char *effort,
                                                bool explicit_model,
                                                const mcode_thread *fallback_thread,
                                                const char *workdir,
                                                const app_settings *settings,
                                                const mcode_model_catalog *models,
                                                mcode_one_shot_pool *pool,
                                                const char *pr_context);
bool mcode_agent_poll_pr_desc(mcode_pr_desc_run *run,
                              char *title_out, size_t title_cap,
                              char *body_out, size_t body_cap,
                              bool *out_ok);
void mcode_agent_pr_desc_stop(mcode_pr_desc_run *run);
void mcode_agent_pr_desc_kill(mcode_pr_desc_run *run);
void mcode_agent_pr_desc_destroy(mcode_pr_desc_run *run);
app_agent_kind mcode_agent_pr_desc_agent(const mcode_pr_desc_run *run);

/* Pure helpers exposed for unit tests:
 * Resolve provider, model, and optional effort for background text-generation tasks
 * (titles, commit messages). Prefers settings->mcode.text_gen_* when configured and
 * available; otherwise falls back to the active thread (or default agent), and optionally any CLI. */
bool mcode_agent_resolve_text_gen(const app_settings *settings,
                                  const mcode_cli_status *clis,
                                  const mcode_thread *thread,
                                  bool fallback_any_cli,
                                  app_agent_kind *out_agent,
                                  char *out_model, size_t out_model_cap,
                                  char *out_effort, size_t out_effort_cap,
                                  bool *out_explicit_model);

/* Resolve low-effort model/effort parameters for one-shot CLI calls without
 * triggering provider model/effort conflicts. */
void mcode_agent_resolve_one_shot_low_effort(const mcode_model_catalog *cat,
                                             app_agent_kind agent,
                                             const char *model,
                                             char *out_model, size_t out_model_cap,
                                             char *out_effort, size_t out_effort_cap);
/* Pick a confirmed fast lightweight model from `cat` for automatic one-shot tasks
 * when the user did not explicitly pin a text-generation model. Returns true if a
 * faster model was selected. */
bool mcode_agent_resolve_one_shot_fast_model(const mcode_model_catalog *cat,
                                             app_agent_kind agent,
                                             const char *current_model,
                                             char *out_model, size_t out_model_cap,
                                             char *out_effort, size_t out_effort_cap);
/* Reserve the next staggered launch timestamp for an Antigravity process. */
double mcode_agent_reserve_agy_launch_slot(double *next_slot, double now, double min_gap_s);
/* Extract and sanitize a single-line commit message from provider CLI output. */
bool mcode_agent_sanitize_commit_msg(const char *raw, char *out, size_t cap);
bool mcode_agent_parse_commit_msg_response(app_agent_kind agent, const char *raw, size_t len,
                                           char *out, size_t cap);
bool mcode_agent_sanitize_pr_desc(const char *raw,
                                  char *title_out, size_t title_cap,
                                  char *body_out, size_t body_cap);
bool mcode_agent_parse_pr_desc_response(app_agent_kind agent, const char *raw, size_t len,
                                        char *title_out, size_t title_cap,
                                        char *body_out, size_t body_cap);

/* Classify whether a non-zero command exit represents a benign read-only probe
 * (e.g., rg/grep no matches, ls/stat on missing optional files, git status outside a repo).
 * Pass exit_code < 0 when the numeric exit code is unknown. */
bool mcode_command_is_benign_probe_exit(const char *cmd, const char *output, int exit_code);
bool mcode_tool_is_benign_probe_failure(const char *tool_name, const char *input,
                                        const char *output, int exit_code);

/* Format a bounded prior-conversation preamble when continuing a thread without
 * a provider session_id (e.g., after fork or rewind). Returns true if non-empty. */
bool mcode_agent_format_prior_context(const mcode_thread *thread, size_t max_bytes,
                                      mcode_str *out);

/* Exposed for unit tests: feed a single output line through a provider's parser
 * directly into a thread & turn (without spawning a subprocess). */
void mcode_agent_parse_line_for_test(app_agent_kind agent, mcode_thread *thread,
                                     mcode_turn *turn, const char *line, bool is_stderr);

#endif
