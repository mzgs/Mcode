#ifndef MCODE_UI_INTERNAL_H
#define MCODE_UI_INTERNAL_H

#include "mcode_ui.h"

/* Shared recessed chrome background for sidebars, status bar, and toolbars. */
static inline cui_color mcode_ui_chrome_bg(cui_ctx *ui) {
    return app_theme_current(ui)->chrome_bg;
}

/* Shared input/control surface fill sitting on recessed chrome rails. */
static inline cui_color mcode_ui_chrome_input_bg(cui_ctx *ui) {
    return app_theme_current(ui)->chrome_input_bg;
}

void mcode_ui_mark_dirty(mcode_app *app);
void mcode_ui_set_project_collapsed(mcode_app *app, mcode_project *proj, bool collapsed);
void mcode_ui_set_remote_worker_collapsed(mcode_app *app, const char *worker_id, bool collapsed);
bool mcode_ui_flush_remote_project_config(mcode_app *app, cui_ctx *ui, mcode_project *proj);
void mcode_ui_flush_dirty_remote_projects(mcode_app *app, cui_ctx *ui);
void mcode_ui_focus_composer(mcode_app *app, cui_ctx *ui);
void mcode_ui_select_thread(mcode_app *app, const char *thread_id);

static inline bool mcode_thread_needs_approval(const mcode_thread *t) {
    return t && mcode_thread_is_running(t) && t->pending_approval.active;
}

static inline bool mcode_thread_needs_question(const mcode_thread *t) {
    return t && t->pending_question.active && t->pending_question.count > 0 &&
           (mcode_thread_is_running(t) || t->pending_question.is_async);
}

static inline bool mcode_thread_needs_attention(const mcode_thread *t) {
    return mcode_thread_needs_approval(t) || mcode_thread_needs_question(t);
}

void mcode_ui_count_active_runs(const mcode_store *store, int *out_running, int *out_waiting);
int mcode_ui_find_next_attention_thread(const mcode_store *store, const char *current_thread_id,
                                        bool on_inspector_tab);
void mcode_ui_refresh_thread_diff(mcode_thread *thread);
bool mcode_ui_active_workspace(mcode_app *app, char *workdir_out, size_t workdir_cap,
                               bool *out_is_git, mcode_remote_ws_ref *out_remote,
                               mcode_project **out_proj, mcode_thread **out_thread);
bool mcode_ui_remote_ws_is_ready(const mcode_app *app, const mcode_remote_ws_ref *ws);
bool mcode_ui_remote_term_is_ready(const mcode_app *app, const mcode_remote_ws_ref *ws);
void mcode_ui_refresh_workspace_git(mcode_app *app);
void mcode_ui_toggle_file_tree_node(mcode_app *app, int node_idx);
void mcode_ui_load_workspace_diff(mcode_app *app);
bool mcode_ui_start_git_op(mcode_app *app, cui_ctx *ui, mcode_git_op_kind kind,
                           const char *workdir, bool commit_followup);
bool mcode_ui_start_local_commit(mcode_app *app, cui_ctx *ui, const char *workdir,
                                 const char *project_id, const char *message,
                                 bool staged_only, bool from_dialog,
                                 mcode_post_commit_action post_action);
void mcode_ui_perform_sidebar_commit(mcode_app *app, cui_ctx *ui, const char *workdir,
                                     mcode_post_commit_action post_action);
bool mcode_ui_is_git_op_running(const mcode_app *app, const char *workdir);
bool mcode_ui_is_remote_commit_running(const mcode_app *app, const char *workdir);
void mcode_ui_clear_remote_commit(mcode_app *app);
mcode_git_op_kind mcode_ui_active_git_op_kind(const mcode_app *app, const char *workdir);
void mcode_ui_open_discard_all_dialog(mcode_app *app, const char *workdir);
void mcode_ui_open_discard_file_dialog(mcode_app *app, const char *workdir,
                                       const char *rel_path, bool untracked);
void mcode_ui_open_drop_stash_dialog(mcode_app *app, const char *workdir, const char *stash_ref);
void mcode_ui_perform_discard(mcode_app *app, cui_ctx *ui);
void mcode_ui_invalidate_project_file_cache(mcode_app *app);
void mcode_ui_ensure_project_file_cache(mcode_app *app, const char *root_path, bool is_git);
typedef enum {
    MCODE_OPEN_FILE_ERROR = 0,
    MCODE_OPEN_FILE_OPENED,
    MCODE_OPEN_FILE_UNPREVIEWABLE,
} mcode_open_file_status;

void mcode_ui_open_diff_file(mcode_app *app, int file_idx);
bool mcode_ui_local_file_can_preview(mcode_app *app, cui_ctx *ui,
                                     const char *root_path, const char *rel_path);
mcode_open_file_status mcode_ui_open_file_preview(mcode_app *app, cui_ctx *ui,
                                                  const char *root_path, const char *rel_path);
mcode_open_file_status mcode_ui_open_file_at_line(mcode_app *app, cui_ctx *ui,
                                                  const char *root_path, const char *rel_path,
                                                  int line);
mcode_open_file_status mcode_ui_open_file_at_line_ex(mcode_app *app, cui_ctx *ui,
                                                     const char *root_path,
                                                     const mcode_remote_ws_ref *remote,
                                                     const char *rel_path, int line);
void mcode_ui_open_commit_tab(mcode_app *app, cui_ctx *ui, const char *workdir,
                              const char *hash, const char *subject);
bool mcode_ui_save_inspector_tab(mcode_app *app, cui_ctx *ui, int tab_idx);
bool mcode_ui_save_inspector_tab_ex(mcode_app *app, cui_ctx *ui, int tab_idx, bool force);
void mcode_ui_reload_inspector_tab(mcode_app *app, cui_ctx *ui, int tab_idx);
void mcode_ui_load_full_inspector_tab(mcode_app *app, cui_ctx *ui, int tab_idx);
void mcode_ui_sync_open_file_tabs(mcode_app *app, const char *workdir_filter);
bool mcode_ui_request_close_tab(mcode_app *app, int tab_idx);
bool mcode_ui_request_close_all_tabs(mcode_app *app);
bool mcode_ui_request_close_other_tabs(mcode_app *app, int keep_tab_id);
void mcode_ui_finish_unsaved_action(mcode_app *app, cui_ctx *ui, bool save_first);
void mcode_ui_close_inspector_tab(mcode_app *app, int tab_idx);
void mcode_ui_close_inspector(mcode_app *app);
bool mcode_ui_any_modal_open(const mcode_app *app);

/* Git tools, File CRUD, Quick Open, Project Search modals */
void mcode_ui_open_git_tools(mcode_app *app, cui_ctx *ui, int tab_idx);
void mcode_ui_refresh_git_tools(mcode_app *app);
bool mcode_ui_rename_path(mcode_app *app, const char *workdir, const char *from,
                          const char *to, char *err, size_t err_cap);
void mcode_ui_open_fs_modal(mcode_app *app, mcode_fs_modal_kind kind,
                            const char *workdir, const char *target_rel);
void mcode_ui_open_quick_open(mcode_app *app, cui_ctx *ui);
void mcode_ui_open_project_search(mcode_app *app, cui_ctx *ui);
void mcode_ui_open_android_emulator(mcode_app *app, cui_ctx *ui);
void mcode_ui_close_android_emulator(mcode_app *app, cui_ctx *ui);
void mcode_ui_toggle_android_emulator(mcode_app *app, cui_ctx *ui);
int mcode_ui_active_android_project_kind(mcode_app *app);
bool mcode_ui_android_is_starting_run(const mcode_app *app);
void mcode_ui_run_android_debug(mcode_app *app, cui_ctx *ui);
void mcode_ui_build_android_aab(mcode_app *app, cui_ctx *ui);
bool mcode_ui_android_is_connected(const mcode_app *app);
bool mcode_ui_android_is_stopping(const mcode_app *app);
bool mcode_ui_android_has_modal_open(const mcode_app *app);
bool mcode_ui_android_install_apk(mcode_app *app, cui_ctx *ui, const char *apk_path);
void mcode_ui_android_draw_dialogs(mcode_app *app, cui_ctx *ui);
void mcode_ui_android_poll(mcode_app *app, cui_ctx *ui);
void mcode_ui_android_begin_shutdown(mcode_app *app);
void mcode_ui_android_shutdown(mcode_app *app);
void mcode_ui_android_set_test_logcat(mcode_app *app, const void *entries, int count);
typedef enum {
    MCODE_LOGCAT_CTX_COPY = 1,
    MCODE_LOGCAT_CTX_SEND_CHAT,
    MCODE_LOGCAT_CTX_SEND_CRASH,
    MCODE_LOGCAT_CTX_SELECT_ALL,
    MCODE_LOGCAT_CTX_CLEAR_SEL,
    MCODE_LOGCAT_CTX_CLEAR_LOGCAT,
} mcode_logcat_ctx_action;
bool mcode_ui_android_logcat_ctx_info(const mcode_app *app, bool *out_has_sel,
                                      bool *out_has_crash, int *out_vis_count,
                                      int *out_total_count);
void mcode_ui_android_logcat_ctx_action(mcode_app *app, cui_ctx *ui,
                                        mcode_logcat_ctx_action action);
void mcode_ui_open_ios_simulator(mcode_app *app, cui_ctx *ui);
void mcode_ui_close_ios_simulator(mcode_app *app, cui_ctx *ui);
void mcode_ui_toggle_ios_simulator(mcode_app *app, cui_ctx *ui);
int mcode_ui_active_ios_project_kind(mcode_app *app);
bool mcode_ui_ios_is_starting_run(const mcode_app *app);
bool mcode_ui_ios_is_launching(const mcode_app *app);
void mcode_ui_run_ios_app(mcode_app *app, cui_ctx *ui);
void mcode_ui_rebuild_ios_app(mcode_app *app, cui_ctx *ui);
bool mcode_ui_ios_is_connected(const mcode_app *app);
bool mcode_ui_ios_is_stopping(const mcode_app *app);
bool mcode_ui_ios_has_modal_open(const mcode_app *app);
void mcode_ui_ios_draw_dialogs(mcode_app *app, cui_ctx *ui);
void mcode_ui_ios_poll(mcode_app *app, cui_ctx *ui);
void mcode_ui_ios_begin_shutdown(mcode_app *app);
void mcode_ui_ios_shutdown(mcode_app *app);
void mcode_ui_ios_set_test_state(mcode_app *app, const void *snap_ptr,
                                 const void *logs_ptr, int log_count);
void mcode_ui_fork_thread(mcode_app *app, cui_ctx *ui, const char *thread_id, int up_to_turn);
void mcode_ui_rewind_turn(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                          int turn_idx, bool restore_checkpoint);
void mcode_ui_export_thread_markdown(mcode_app *app, cui_ctx *ui, const mcode_thread *thread);

/* Multi-tab terminal helpers */
cui_vterm_session *mcode_ui_active_terminal(mcode_app *app);
bool mcode_ui_term_tab_matches(const mcode_term_tab *tab, const char *project_id, const char *cwd);
bool mcode_ui_can_add_terminal_tab(const mcode_app *app, const char *project_id, const char *cwd);
bool mcode_ui_add_terminal_tab(mcode_app *app, const char *cwd, const char *project_id);
bool mcode_ui_add_terminal_tab_cmd(mcode_app *app, const char *cwd, const char *project_id,
                                   const char *label_override,
                                   const char *exe, const char *const *argv);
void mcode_ui_close_terminal_tab(mcode_app *app, int idx);
void mcode_ui_close_project_terminals(mcode_app *app, const char *project_id);
bool mcode_ui_poll_terminals(mcode_app *app, bool *out_any_visible_running);
void mcode_ui_destroy_all_terminals(mcode_app *app);
void mcode_ui_handle_remote_term_event(mcode_app *app, const mcode_remote_ws_event *ev);
void mcode_ui_sync_remote_terminals(mcode_app *app);
bool mcode_ui_restart_active_terminal(mcode_app *app, const char *project_id, const char *cwd);

/* External editor launcher helpers */
void mcode_ui_editor_action_label(const mcode_app *app, char *out, size_t cap);
bool mcode_ui_open_in_editor(mcode_app *app, cui_ctx *ui, const char *target_path,
                             const char *workdir, int line, bool is_dir);

/* Commit message auto-generation & shared input with trailing sparkle button */
void mcode_ui_start_commit_msg_gen(mcode_app *app, cui_ctx *ui, const char *workdir,
                                   bool staged_only, mcode_commit_gen_target target);
bool mcode_ui_start_commit_msg_gen_ex(mcode_app *app, cui_ctx *ui, const char *workdir,
                                      bool staged_only, mcode_commit_gen_target target,
                                      mcode_post_commit_action post_action);
void mcode_ui_cancel_commit_msg_gen(mcode_app *app);
bool mcode_ui_is_generating_commit_msg(const mcode_app *app, mcode_commit_gen_target target);
void mcode_ui_start_pr_desc_gen(mcode_app *app, cui_ctx *ui, const char *workdir);
void mcode_ui_cancel_pr_desc_gen(mcode_app *app);
bool mcode_ui_is_generating_pr_desc(const mcode_app *app);
int mcode_ui_draw_commit_msg_input(mcode_app *app, cui_ctx *ui, const char *id,
                                   char *buf, size_t cap, const char *placeholder,
                                   cui_control_size size, float font_size,
                                   cui_color bg, cui_color border_color, float radius,
                                   const char *workdir, bool staged_only, bool has_changes,
                                   mcode_commit_gen_target target);

/* Project lifecycle & dialogs */
void mcode_ui_promote_project(mcode_app *app, const char *project_id);
void mcode_ui_open_project_dialog(mcode_app *app, mcode_project_dialog_mode mode);
void mcode_ui_set_project_dialog_parent(mcode_app *app, mcode_project_dialog_mode mode);
void mcode_ui_refresh_discovered_repos(mcode_app *app);
mcode_project *mcode_ui_add_project_and_open(mcode_app *app, cui_ctx *ui,
                                             const char *path, const char *name);
void mcode_ui_remove_project(mcode_app *app, cui_ctx *ui, const char *project_id);
void mcode_ui_init_project_git(mcode_app *app, cui_ctx *ui, mcode_project *proj);
void mcode_ui_open_project_actions_for(mcode_app *app, cui_ctx *ui, const char *project_id);
void mcode_ui_open_snippets_dialog(mcode_app *app, cui_ctx *ui, int scope, const char *prefill_body);
bool mcode_ui_insert_snippet_into_composer(mcode_app *app, cui_ctx *ui, const char *body, bool replace_draft);
void mcode_ui_open_rename_project(mcode_app *app, const mcode_project *proj);
void mcode_ui_open_rename_thread(mcode_app *app, const mcode_thread *thread);
bool mcode_ui_start_clone(mcode_app *app, cui_ctx *ui, const char *url,
                          const char *parent_dir, const char *folder_name);
void mcode_ui_cancel_clone(mcode_app *app);
void mcode_ui_github_refresh(mcode_app *app);
void mcode_ui_open_github_token_settings(mcode_app *app, cui_ctx *ui);
bool mcode_ui_start_github_clone(mcode_app *app, cui_ctx *ui,
                                 const mcode_github_repo *repo,
                                 const char *parent_dir);

/* Thread lifecycle */
mcode_thread *mcode_ui_create_thread(mcode_app *app, cui_ctx *ui, mcode_project *proj,
                                     const char *title, app_agent_kind agent,
                                     const char *model, mcode_permission_mode perm_mode);
mcode_thread *mcode_ui_create_thread_ex(mcode_app *app, cui_ctx *ui, mcode_project *proj,
                                        const char *title, app_agent_kind agent,
                                        const char *model, mcode_permission_mode perm_mode,
                                        bool use_worktree, const char *wt_branch);
mcode_thread *mcode_ui_quick_new_thread(mcode_app *app, cui_ctx *ui, mcode_project *proj);
mcode_thread *mcode_ui_select_project(mcode_app *app, cui_ctx *ui, mcode_project *proj);
void mcode_ui_open_new_thread_dialog(mcode_app *app, const mcode_project *proj);
void mcode_ui_open_provider_test(mcode_app *app, const mcode_project *proj);
void mcode_ui_start_provider_test(mcode_app *app, cui_ctx *ui, const mcode_project *proj);
void mcode_ui_save_default_model(mcode_app *app, app_agent_kind agent,
                                 const char *model, const char *effort);
void mcode_ui_save_default_perm_mode(mcode_app *app, mcode_permission_mode mode);

bool mcode_ui_send_prompt_ex(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                             const char *prompt, const char *const *images, int image_count);
void mcode_ui_queue_message_ex(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                               const char *prompt, const char *const *images, int image_count);
bool mcode_ui_steer_message_ex(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                               const char *prompt, const char *const *images, int image_count);
void mcode_ui_steer_queued_item(mcode_app *app, cui_ctx *ui, mcode_thread *thread, int index);
void mcode_ui_send_next_queued(mcode_app *app, cui_ctx *ui, mcode_thread *thread);
void mcode_ui_clear_queue(mcode_app *app, cui_ctx *ui, mcode_thread *thread);
void mcode_ui_remove_queued_item(mcode_app *app, cui_ctx *ui, mcode_thread *thread, int index);
void mcode_ui_move_queued_item(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                               int from_idx, int to_idx);
bool mcode_ui_edit_queued_item(mcode_app *app, cui_ctx *ui, mcode_thread *thread, int index);
void mcode_ui_cancel_pending_steer(mcode_app *app, cui_ctx *ui, mcode_thread *thread);
void mcode_ui_stop_thread(mcode_app *app, cui_ctx *ui, mcode_thread *thread);
void mcode_ui_delete_thread(mcode_app *app, cui_ctx *ui, const char *thread_id);

bool mcode_ui_ensure_terminal(mcode_app *app, const char *cwd);
bool mcode_ui_ensure_terminal_for(mcode_app *app, const char *project_id, const char *cwd,
                                  bool focus_if_switched);
bool mcode_ui_terminal_is_focused(const mcode_app *app, cui_ctx *ui);
void mcode_ui_run_terminal_cmd(mcode_app *app, cui_ctx *ui, const char *cmd, const char *cwd);

void mcode_ui_format_elapsed(float seconds, char *out, size_t cap);
const char *mcode_ui_format_live_status(const char *status_text, const char *workdir,
                                        char *out, size_t cap);
void mcode_ui_format_file_size(int64_t bytes, char *out, size_t cap);
bool mcode_ui_contains_icase(const char *hay, const char *needle);
bool mcode_ui_str_is_blank(const char *s);
bool mcode_ui_score_path_match(const char *path, const char *query, int *out_score);
void mcode_ui_split_path_dir_base(const char *path, char *dir_out, size_t dir_cap,
                                  const char **base_out);
const char *mcode_ui_resolve_file_icon_name(const char *filename, bool dark);
void mcode_ui_file_icons_reset(void);
void mcode_ui_draw_file_type_icon(cui_ctx *ui, const char *filename, bool muted);
void mcode_ui_draw_project_badge(cui_ctx *ui, const char *name, float size);
void mcode_ui_draw_provider_icon(mcode_app *app, cui_ctx *ui, app_agent_kind agent,
                                 float size, cui_color tint);

/* Shared local & remote image resolution, LRU texture cache, and inline preview cards */
void mcode_ui_images_begin_frame(mcode_app *app, cui_ctx *ui);
void mcode_ui_images_shutdown(mcode_app *app);
void mcode_ui_images_prune_cache(mcode_app *app);
bool mcode_ui_paste_clipboard_image(mcode_app *app, char *out_path, size_t out_cap);
void mcode_ui_set_test_clipboard_files(const char *const *paths, int count);
bool mcode_ui_attach_composer_path(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                                   const char *fpath, bool *out_was_image);
bool mcode_ui_extract_selection_lines(const char *text, int cursor, int anchor,
                                      int *out_start, int *out_end,
                                      int *out_start_line, int *out_end_line);
bool mcode_ui_append_chat_snippet(char *draft, size_t cap,
                                  const char *header, const char *lang,
                                  const char *snippet, size_t snippet_len,
                                  bool *out_truncated);
bool mcode_ui_send_path_to_chat(mcode_app *app, cui_ctx *ui,
                                const char *path, int line, bool is_dir);
bool mcode_ui_send_snippet_to_chat(mcode_app *app, cui_ctx *ui,
                                   const char *header, const char *lang,
                                   const char *snippet, size_t snippet_len,
                                   const char *toast_label);
bool mcode_ui_images_poll(mcode_app *app, bool *out_loading);
bool mcode_image_is_http_url(const char *s);
bool mcode_image_has_supported_ext(const char *path);
bool mcode_media_has_external_ext(const char *path);
const char *mcode_image_display_label(const char *abs_path, const char *caption);
bool mcode_ui_resolve_local_path(const char *raw_link, const char *workdir,
                                 bool strip_line_suffix,
                                 char *out_path, size_t out_cap);
bool mcode_ui_resolve_remote_image(mcode_app *app, const char *url,
                                   char *out_path, size_t out_cap, bool *out_loading);
bool mcode_ui_resolve_worker_image(mcode_app *app, const mcode_remote_ws_ref *ws,
                                   const char *raw_path, const char *git_ref,
                                   char *out_path, size_t out_cap, bool *out_loading);
bool mcode_ui_resolve_thread_image(mcode_app *app, cui_ctx *ui, const mcode_thread *thread,
                                   const char *raw, bool require_ext,
                                   char *out_path, size_t out_cap, bool *out_loading,
                                   char *out_label, size_t label_cap);
void mcode_ui_worker_image_handle_event(mcode_app *app, const mcode_remote_ws_event *ev);
bool mcode_ui_worker_image_handle_error(mcode_app *app, const char *req_id);
void mcode_ui_worker_image_invalidate(mcode_app *app, const mcode_remote_ws_ref *ws,
                                      const char *raw_path, const char *git_ref);
void mcode_ui_worker_image_retry_failed(mcode_app *app, const char *worker_id);
bool mcode_ui_worker_image_lookup_cache(const mcode_app *app, const char *cache_path,
                                        mcode_remote_ws_ref *out_ws,
                                        char *out_remote_path, size_t out_cap);
const mcode_image_cache_entry *mcode_ui_image_get(mcode_app *app, cui_ctx *ui,
                                                  const char *abs_path);
void mcode_ui_open_image_lightbox(mcode_app *app, const char *abs_path, const char *title);
void mcode_ui_open_remote_image_lightbox(mcode_app *app, const mcode_remote_ws_ref *ws,
                                         const char *remote_path, const char *title);
bool mcode_ui_draw_image_preview_card(mcode_app *app, cui_ctx *ui, const char *id,
                                      const char *abs_path, const char *caption,
                                      float max_w, float max_h, bool compact);
bool mcode_ui_draw_image_preview_card_ex(mcode_app *app, cui_ctx *ui, const char *id,
                                         const char *abs_path, const char *caption,
                                         float max_w, float max_h, bool compact,
                                         bool *out_removed);
void mcode_ui_draw_image_loading_card(cui_ctx *ui, const char *caption, float max_w);

/* Panel renderers */
void mcode_ui_draw_sidebar(mcode_app *app, cui_ctx *ui);
void mcode_ui_keep_thread_scrolls_alive(mcode_app *app, cui_ctx *ui);
void mcode_ui_keep_workspace_states_alive(mcode_app *app, cui_ctx *ui);
const char *mcode_ui_ws_scroll_id(const mcode_app *app, const char *base, char *buf, size_t cap);
void mcode_ui_draw_chat(mcode_app *app, cui_ctx *ui, mcode_thread *thread);
void mcode_ui_draw_workspace_main(mcode_app *app, cui_ctx *ui, mcode_thread *thread);
void mcode_ui_draw_diff(mcode_app *app, cui_ctx *ui, mcode_thread *thread);
void mcode_ui_draw_android(mcode_app *app, cui_ctx *ui);
void mcode_ui_draw_ios(mcode_app *app, cui_ctx *ui);
void mcode_ui_draw_smartphone_icon(cui_ctx *ui, const char *id, float size, cui_color color);
typedef bool (*mcode_open_url_fn)(const char *url, void *user);
void mcode_ui_set_test_open_url(mcode_open_url_fn fn, void *user);
typedef bool (*mcode_file_dialog_fn)(bool save, const char *title, const char *default_dir,
                                     const char *default_name, const char *filter_name,
                                     const char *filter, char *out, size_t cap, void *user);
void mcode_ui_set_test_file_dialog(mcode_file_dialog_fn fn, void *user);
typedef bool (*mcode_reveal_file_fn)(const char *path, void *user);
void mcode_ui_set_test_reveal_file(mcode_reveal_file_fn fn, void *user);
bool mcode_ui_android_reveal_file(const char *path);
/* Test hook for native Quick Look. `paths == NULL && count == 0` signals close (!update_only)
 * or step by `start_index` (update_only). */
typedef bool (*mcode_quick_preview_fn)(bool update_only, const char *const *paths, int count,
                                       int start_index, cui_rect src_rect, void *user);
void mcode_ui_set_test_quick_preview(mcode_quick_preview_fn fn, bool (*is_visible)(void *user), void *user);
bool mcode_ui_open_chat_file(mcode_app *app, cui_ctx *ui,
                             const char *full_path, const char *workdir, int line);
bool mcode_ui_open_chat_file_context_menu(mcode_app *app, cui_ctx *ui,
                                          const char *full_path, const char *workdir,
                                          int line, bool is_image, const char *label);
bool mcode_ui_open_remote_image_context_menu(mcode_app *app, cui_ctx *ui,
                                             const mcode_remote_ws_ref *ws,
                                             const char *remote_path,
                                             const char *cache_path,
                                             const char *label);
void mcode_ui_open_terminal_context_menu(mcode_app *app, cui_ctx *ui,
                                         const char *cwd, const char *project_id);
void mcode_ui_open_logcat_context_menu(mcode_app *app, cui_ctx *ui);
void mcode_ui_draw_file_context_menu(mcode_app *app, cui_ctx *ui);
void mcode_ui_draw_terminal(mcode_app *app, cui_ctx *ui, mcode_thread *thread);
void mcode_ui_draw_status_usage(mcode_app *app, cui_ctx *ui, mcode_thread *thread);
void mcode_ui_mobile_run_set_running(mcode_app *app, mcode_run_target_kind target, const char *stage);
void mcode_ui_mobile_run_set_success(mcode_app *app, cui_ctx *ui, mcode_run_target_kind target,
                                     const char *text, const char *detail, const char *reveal_path);
void mcode_ui_mobile_run_set_error(mcode_app *app, mcode_run_target_kind target,
                                   const char *label, const char *summary, const char *full_log);
void mcode_ui_mobile_run_clear(mcode_app *app, mcode_run_target_kind target);
void mcode_ui_draw_status_mobile_run(mcode_app *app, cui_ctx *ui);
void mcode_ui_draw_status_cli_updates(mcode_app *app, cui_ctx *ui);
const mcode_cli_install_plan *mcode_ui_cli_install_plan(mcode_app *app, app_agent_kind agent);
bool mcode_ui_start_cli_install(mcode_app *app, cui_ctx *ui, app_agent_kind agent);
void mcode_ui_draw_cli_install_button(mcode_app *app, cui_ctx *ui, app_agent_kind agent,
                                      bool include_name, cui_control_size size,
                                      cui_button_variant variant);
void mcode_ui_draw_composer_usage_ring(mcode_app *app, cui_ctx *ui, const mcode_thread *thread,
                                       cui_placement hover_placement);
bool mcode_ui_draw_text_gen_picker(mcode_app *app, cui_ctx *ui, app_settings *settings);

/* Remote machines settings view & Add Remote Project modal */
void mcode_ui_draw_remote_settings(cui_ctx *ui, void *user);
void mcode_ui_open_remote_project_modal(mcode_app *app, const char *worker_id);
void mcode_ui_draw_remote_project_modal(mcode_app *app, cui_ctx *ui);
void mcode_ui_draw_quick_open(mcode_app *app, cui_ctx *ui);
void mcode_ui_draw_dialogs(mcode_app *app, cui_ctx *ui);

#endif
