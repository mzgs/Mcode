#ifndef MCODE_GIT_H
#define MCODE_GIT_H

#include "mcode_types.h"
#include "platform.h"
#include <stdbool.h>
#include <stddef.h>

/* Inspect a directory: checks whether it is inside a Git repo, finds its current branch and origin URL. */
bool mcode_git_inspect_repo(const char *dir, bool *is_repo,
                            char *branch_out, size_t branch_cap,
                            char *remote_out, size_t remote_cap);

/* Initialize a new Git repository in `dir` (`git init`). */
bool mcode_git_init_repo(const char *dir, char *err, size_t err_cap);

/* Resolve the default parent folder for new/cloned projects (~/.mcode/projects). */
void mcode_git_default_projects_dir(char *out, size_t cap);

/* Create a new project folder `<parent_dir>/<folder_name>` and optionally run `git init`. */
bool mcode_git_create_project_dir(const char *parent_dir, const char *folder_name,
                                  bool init_git, char *out_path, size_t out_cap,
                                  char *err, size_t err_cap);

/* Extract a default folder name from a Git remote URL (https or ssh). */
void mcode_git_repo_name_from_url(const char *url, char *out, size_t out_cap);

/* Format a path with a leading `~` when inside the user's home directory. */
void mcode_git_shorten_home_path(const char *path, char *out, size_t out_cap);

typedef struct {
    char name[MCODE_NAME_MAX];
    char path[MCODE_PATH_MAX];
    int64_t mtime;
} mcode_discovered_repo;

/* Discover local Git repositories (1 level deep) in common workspace folders + optional `extra_dir`. */
int mcode_git_discover_repos(const char *extra_dir, mcode_discovered_repo *out, int max_count);

/* Refresh changed files (`git status --porcelain` + `git diff --numstat`) for a working directory.
 * Caller owns *out_files (freed with free()). */
bool mcode_git_list_changes(const char *workdir,
                            mcode_diff_file **out_files, int *out_count,
                            int *out_total_added, int *out_total_removed);

/* Load before (HEAD) and after (working tree) UTF-8 contents of a file for cui_diff_view.
 * Caller frees *out_old and *out_new. */
bool mcode_git_load_file_diff(const char *workdir, const mcode_diff_file *file,
                              char **out_old, char **out_new);

/* Detect a cui_diff_view / cui_code_block language ID from a file path extension. */
const char *mcode_lang_from_path(const char *path);

/* Stage all changes and commit with `message`. */
bool mcode_git_commit_all(const char *workdir, const char *message,
                          char *err, size_t err_cap);

/* Commit currently staged changes only (`git commit -m <message>`). */
bool mcode_git_commit_staged(const char *workdir, const char *message,
                             char *err, size_t err_cap);

/* Collect a bounded summary of pending changes (recent commits, changed files,
 * diff stats, patch hunks, and untracked file snippets) for commit message
 * generation. If `staged_only` is true, inspects staged changes only.
 * Caller owns *out_context (freed with free()). */
bool mcode_git_collect_commit_context(const char *workdir, bool staged_only,
                                      size_t max_bytes, char **out_context);

/* Collect a bounded PR summary context (branch, base branch, branch commit log,
 * base...HEAD diff stat & patch, plus any uncommitted changes) for AI PR title
 * and description generation. Caller owns *out_context (freed with free()). */
bool mcode_git_collect_pr_context(const char *workdir, size_t max_bytes,
                                  char **out_context);

/* Stage / unstage individual files or all files. */
bool mcode_git_stage_file(const char *workdir, const char *rel_path,
                          char *err, size_t err_cap);
bool mcode_git_unstage_file(const char *workdir, const char *rel_path,
                            char *err, size_t err_cap);
bool mcode_git_stage_all(const char *workdir, char *err, size_t err_cap);
bool mcode_git_unstage_all(const char *workdir, char *err, size_t err_cap);

/* Discard all unstaged working tree changes and remove untracked (non-ignored) files.
 * Preserves staged index changes and gitignored files. */
bool mcode_git_discard_all(const char *workdir, char *err, size_t err_cap);

/* Discard unstaged changes in a single file (or delete an untracked file). */
bool mcode_git_discard_file(const char *workdir, const char *rel_path,
                            bool is_untracked, char *err, size_t err_cap);

/* Append `rel_path` to `.gitignore` (if not already present) and remove it from the Git index
 * (`git rm --cached`) without deleting the working-tree file. */
bool mcode_git_add_to_gitignore(const char *workdir, const char *rel_path,
                                char *err, size_t err_cap);

/* Resolve a merge conflict on `rel_path` by taking --ours or --theirs and staging it. */
bool mcode_git_resolve_conflict(const char *workdir, const char *rel_path,
                                bool use_ours, char *err, size_t err_cap);

/* Extract a binary/text object from git (`spec`, e.g. "HEAD:img.png" or ":img.png")
 * into memory (caller frees *out_buf) or directly to `dest_path` (up to `max_bytes`). */
bool mcode_git_extract_ref_bytes(const char *workdir, const char *spec,
                                 size_t max_bytes, uint8_t **out_buf, size_t *out_len);
bool mcode_git_extract_ref_to_file(const char *workdir, const char *spec,
                                   const char *dest_path, size_t max_bytes);

typedef struct {
    char name[MCODE_BRANCH_MAX];
    bool is_current;
    bool is_remote;
    char upstream[MCODE_BRANCH_MAX];
} mcode_git_branch;

int mcode_git_list_branches(const char *workdir, mcode_git_branch *out, int max_count);
bool mcode_git_checkout_branch(const char *workdir, const char *branch,
                               char *err, size_t err_cap);
bool mcode_git_create_branch(const char *workdir, const char *branch,
                             const char *start_point, char *err, size_t err_cap);
bool mcode_git_delete_branch(const char *workdir, const char *branch,
                             bool force, char *err, size_t err_cap);

typedef struct {
    char path[MCODE_PATH_MAX];
    char branch[MCODE_BRANCH_MAX];
    char head[48];
    bool is_main;
    bool is_bare;
} mcode_git_worktree;

int mcode_git_list_worktrees(const char *workdir, mcode_git_worktree *out, int max_count);
/* Resolve the test baseline, creating a private Git snapshot when the folder has no commit. */
bool mcode_git_prepare_test_repo(const char *project_dir, const char *test_id,
                                 char *repo, size_t repo_cap, char *commit, size_t commit_cap,
                                 char *err, size_t err_cap);
/* Use project_dir for the run folder when it differs from repo_dir. A start commit requires a new branch. */
bool mcode_git_worktree_add(const char *repo_dir, const char *project_dir,
                            const char *branch_name, const char *start_commit,
                            char *out_path, size_t out_cap,
                            char *out_branch, size_t branch_cap,
                            char *err, size_t err_cap);
bool mcode_git_worktree_remove(const char *repo_dir, const char *wt_path,
                               bool force, char *err, size_t err_cap);

typedef struct {
    char ref[32];
    char message[256];
    char date[64];
} mcode_git_stash_entry;

int mcode_git_stash_list(const char *workdir, mcode_git_stash_entry *out, int max_count);
bool mcode_git_stash_push(const char *workdir, const char *message,
                          bool include_untracked, char *err, size_t err_cap);
bool mcode_git_stash_pop(const char *workdir, const char *ref,
                         char *err, size_t err_cap);
bool mcode_git_stash_apply(const char *workdir, const char *ref,
                           char *err, size_t err_cap);
bool mcode_git_stash_drop(const char *workdir, const char *ref,
                          char *err, size_t err_cap);

typedef struct {
    char hash[48];
    char short_hash[16];
    char subject[256];
    char author[96];
    char date[64];
} mcode_git_commit;

int mcode_git_log(const char *workdir, int max_count, mcode_git_commit *out);
bool mcode_git_show_commit(const char *workdir, const char *hash,
                           size_t max_bytes, char **out_patch);

/* Non-destructive working-tree checkpointing (tracked + non-ignored untracked files)
 * using a temporary index and GC-pinned refs under refs/mcode/checkpoints/. */
bool mcode_git_capture_tree(const char *workdir, char *out_tree, size_t out_cap);
bool mcode_git_restore_tree(const char *workdir, const char *tree_hash,
                            char *err, size_t err_cap);

/* Push current branch to upstream (or `git push -u <remote> HEAD` if no upstream). */
bool mcode_git_push(const char *workdir, char *err, size_t err_cap);

/* Configure the active GitHub personal access token used by Git network commands,
 * Pull Request creation, and GitHub REST API calls (thread-safe). */
void mcode_git_set_github_token(const char *token);
bool mcode_git_get_github_token(char *out, size_t cap);
void mcode_git_set_github_identity(const char *name, const char *email);
bool mcode_git_get_github_identity(char *name_out, size_t name_cap,
                                   char *email_out, size_t email_cap);

typedef struct {
    char *owned[24];
    const char *ptrs[25];
    int count;
} mcode_git_auth_env;

/* Build Git environment overrides using `token_override` (or the configured token if NULL).
 * Uses GIT_CONFIG_COUNT/KEY/VALUE so tokens are never placed on argv or written into .git/config.
 * base_config_count: existing GIT_CONFIG_COUNT when merging (-1 = inspect current process env). */
bool mcode_git_auth_env_build(mcode_git_auth_env *out,
                              const char *token_override,
                              int base_config_count,
                              bool non_interactive,
                              bool rewrite_ssh,
                              bool include_github_token);
void mcode_git_auth_env_free(mcode_git_auth_env *env);

typedef struct {
    bool valid;
    bool is_unborn;      /* true when repository has no commits yet */
    bool is_detached;    /* true when HEAD is detached */
    bool has_remote;     /* true when at least one remote is configured */
    bool has_upstream;   /* true when current branch tracks a live upstream */
    bool upstream_gone;  /* true when configured upstream ref is gone */
    char branch[MCODE_BRANCH_MAX];
    char upstream[MCODE_BRANCH_MAX];
    char remote[64];     /* preferred remote name ("origin" or first configured remote) */
    int ahead;
    int behind;
} mcode_git_sync_status;

/* Inspect local branch / upstream / ahead / behind / remote status (fast, no network). */
bool mcode_git_get_sync_status(const char *workdir, mcode_git_sync_status *out);

typedef enum {
    MCODE_GIT_OP_NONE = 0,
    MCODE_GIT_OP_SYNC,      /* pull then push (if ahead) */
    MCODE_GIT_OP_PUBLISH,   /* git push -u <remote> HEAD */
    MCODE_GIT_OP_PUSH,      /* git push (or -u <remote> HEAD without upstream) */
    MCODE_GIT_OP_PULL,      /* git pull --no-edit */
    MCODE_GIT_OP_FETCH,     /* git fetch */
    MCODE_GIT_OP_COMMIT,    /* local git commit (staged or all) */
} mcode_git_op_kind;

typedef struct mcode_git_op mcode_git_op;

/* Start an asynchronous Git remote operation (sync/publish/push/pull/fetch). */
mcode_git_op *mcode_git_op_start(mcode_git_op_kind kind, const char *workdir,
                                 const char *remote, bool has_upstream);

/* Start an asynchronous local Git commit (staged changes only or all changes). */
mcode_git_op *mcode_git_op_start_commit(const char *workdir, const char *message,
                                        bool staged_only);

/* Poll completion. Returns true once finished and writes result + status/error text. */
bool mcode_git_op_poll(mcode_git_op *op, bool *ok_out, char *msg_out, size_t msg_cap);

/* Request cancellation / immediate termination (safe during shutdown). */
void mcode_git_op_stop(mcode_git_op *op);

/* Join worker thread and free resources. */
void mcode_git_op_destroy(mcode_git_op *op);
void mcode_git_op_destroy_timeout(mcode_git_op *op, int grace_ms);

mcode_git_op_kind mcode_git_op_kind_of(const mcode_git_op *op);
const char *mcode_git_op_workdir(const mcode_git_op *op);

/* Push current branch and create a PR via GitHub REST API when a GitHub token is configured,
 * else build a GitHub/GitLab compare URL.
 * Sets *created_via_api = true if created via API; false when using the browser compare URL fallback. */
bool mcode_git_create_pr(const char *workdir, const char *title, const char *body,
                         char *url_out, size_t url_cap, bool *created_via_api,
                         char *err, size_t err_cap);

/* Convert a git remote URL (ssh or https) + branch into a web compare URL (GitHub/GitLab). */
bool mcode_git_build_pr_url(const char *remote_url, const char *base_branch,
                            const char *head_branch, const char *title,
                            char *url_out, size_t url_cap);

typedef struct {
    char login[96];
    char name[128];
    char email[192];
    int64_t id;
} mcode_github_user;

typedef struct {
    char name[MCODE_NAME_MAX];
    char full_name[192];
    char description[256];
    char clone_url[384];
    char ssh_url[384];
    char language[48];
    char pushed_at[32];
    int stars;
    bool is_private;
    bool is_fork;
    bool is_archived;
} mcode_github_repo;

/* Parse GitHub REST API /user JSON (login, name, email, id). */
bool mcode_github_parse_user_info(const char *json, size_t len, mcode_github_user *out);

/* Parse GitHub REST API /user JSON and extract the GitHub username ("login"). */
bool mcode_github_parse_user_json(const char *json, size_t len,
                                  char *login_out, size_t login_cap);

/* Parse GitHub REST API /user/repos JSON array into up to `max_count` entries. Returns count parsed. */
int mcode_github_parse_repos_json(const char *json, size_t len,
                                  mcode_github_repo *out, int max_count);

/* Parse PR html_url from GitHub POST /repos/{owner}/{repo}/pulls JSON response. */
bool mcode_github_parse_pr_url(const char *json, size_t len,
                               char *url_out, size_t url_cap);

/* Parse default_branch from GitHub GET /repos/{owner}/{repo} JSON response. */
bool mcode_github_parse_default_branch(const char *json, size_t len,
                                       char *branch_out, size_t branch_cap);

/* Format a concise user-facing error from a GitHub API HTTP response / transport error. */
void mcode_github_format_api_error(int status_code, const char *body, size_t body_len,
                                   const char *transport_err, char *out, size_t cap);

/* Fetch authenticated GitHub user via GET https://api.github.com/user. */
bool mcode_github_api_get_user(const char *token,
                               app_updater_abort_fn should_abort, void *abort_user,
                               mcode_github_user *out_user,
                               int *out_status, char *err, size_t err_cap);

/* Fetch accessible GitHub repositories via GET https://api.github.com/user/repos.
 * Returns count >= 0 on success, or -1 on error (see err / out_status). */
int mcode_github_api_list_repos(const char *token,
                                app_updater_abort_fn should_abort, void *abort_user,
                                mcode_github_repo *out_repos, int max_count,
                                int *out_status, char *err, size_t err_cap);

/* Extract canonical lowercase "owner/repo" from a GitHub HTTPS or SSH remote URL. */
bool mcode_github_extract_owner_repo(const char *remote_url, char *out, size_t cap);

#endif
