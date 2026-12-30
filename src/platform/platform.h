#ifndef APP_PLATFORM_H
#define APP_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>

enum {
    APP_WINDOW_POS_MIN = -32768,
    APP_WINDOW_POS_MAX = 32768,
};

/* Platform system theme: 1 dark, 0 light, -1 unknown. */
int app_system_dark(void);

/* Human-readable OS and architecture summary (e.g. "macOS 15.3.1 (arm64)"). */
bool app_os_info(char *out, size_t capacity);

/* Platform-appropriate label for revealing a file/folder in the OS file manager
 * (e.g. "Show in Finder", "Show in Explorer", "Show in File Manager"). */
const char *app_reveal_in_file_manager_label(void);

/* Platform-appropriate label for opening a folder in the OS file manager
 * (e.g. "Open Folder in Finder", "Open Folder in Explorer", "Open Folder in File Manager"). */
const char *app_open_folder_label(void);

/* Reveal and select `path` in the OS file manager. */
bool app_reveal_in_file_manager(const char *path);

/* Native OS Quick Look file preview (macOS QLPreviewPanel; false on other platforms). */
bool app_quick_preview_supported(void);
bool app_quick_preview_is_visible(void);
bool app_quick_preview_toggle(void *native_window, const char *backend,
                              const char *const *paths, int count, int start_index,
                              float src_x, float src_y, float src_w, float src_h);
void app_quick_preview_update(void *native_window, const char *backend,
                              const char *const *paths, int count, int start_index,
                              float src_x, float src_y, float src_w, float src_h);
void app_quick_preview_close(void *native_window, const char *backend);
bool app_quick_preview_step(int delta);

/* Native file open/save dialog with an optional starting folder (`default_dir`).
 * `filter` is semicolon-separated extensions (e.g. "jks;keystore;p12;pfx").
 * Returns true and writes the chosen UTF-8 path to `out` on confirmation. */
bool app_file_dialog(bool save, const char *title, const char *default_dir,
                     const char *default_name, const char *filter_name,
                     const char *filter, char *out, size_t cap);

/* True when the application window currently has OS input focus. */
bool app_window_is_focused(void *native_window, const char *backend);

/* Poll platform hooks on backends without async event callbacks (e.g. X11). */
void app_window_poll_hooks(void *native_window, const char *backend);

/* Save any image currently in the OS clipboard as PNG to `dest_png_path`.
 * Returns true if the clipboard contained an image and it was written to disk. */
bool app_clipboard_save_image(const char *dest_png_path);

/* Read local file paths currently in the OS clipboard (e.g. files copied in Finder/Explorer).
 * Writes up to max_paths NUL-terminated UTF-8 paths and returns the count. */
int app_clipboard_get_file_paths(char (*out_paths)[4096], int max_paths);

/* Fire a native OS desktop notification and/or subtle alert sound (non-blocking). */
void app_notify_os(const char *title, const char *body, bool play_sound);

/* Prevent or allow OS idle system sleep (idempotent, main thread only). */
void app_platform_set_keep_awake(bool active, const char *reason);
bool app_platform_is_keep_awake_active(void);

/* Native recursive workspace filesystem watcher (FSEvents on macOS, inotify on Linux,
 * ReadDirectoryChangesW on Windows). `on_change` runs on a background thread. */
typedef struct app_fs_watch app_fs_watch;
typedef void (*app_fs_watch_cb)(void *user);
app_fs_watch *app_fs_watch_start(const char *root_path, app_fs_watch_cb on_change, void *user);
void app_fs_watch_stop(app_fs_watch *watch);
bool app_fs_watch_path_is_relevant(const char *rel_path);

/* Thread-safe best-effort wakeup of the OS GUI event loop. Returns true if an immediate
 * wakeup was posted (macOS/Win32), false if the caller should use a timed fallback. */
bool app_window_wake_event_loop(void *native_window, const char *backend);

/* Native window helpers (backend is cui_app_backend(NULL)). */
bool app_window_is_normal(void *native_window, const char *backend);
bool app_window_get_pos(void *native_window, const char *backend, int *x, int *y);
bool app_window_get_bounds(void *native_window, const char *backend,
                           bool *fullscreen, bool *normal,
                           int *width, int *height,
                           bool *has_pos, int *x, int *y);
bool app_window_set_pos(void *native_window, const char *backend, int x, int y);
void app_window_center(void *native_window, const char *backend, int width, int height);
void app_window_apply_metadata(void *native_window, const char *backend);
void app_window_set_dark(void *native_window, const char *backend, bool dark);
bool app_window_enable_integrated_titlebar(void *native_window, const char *backend, float height);
float app_window_titlebar_left_inset(void *native_window, const char *backend);
void app_window_start_drag(void *native_window, const char *backend);
void app_window_titlebar_double_click(void *native_window, const char *backend);
void app_platform_flush_window_close(void);
void app_platform_shutdown(void);

typedef struct {
    void *user;
    void (*on_moved)(void *user);
    bool (*on_close_request)(void *user); /* Return false to veto window close / quit */
    void (*on_closing)(void *user);
    void (*on_theme_changed)(void *user);
    void (*on_focused)(void *user);
} app_window_hooks;
void app_window_set_hooks(void *native_window, const char *backend, const app_window_hooks *hooks);

#ifdef __APPLE__
/* Test helper: round-trip a Finder-style fileReferenceURL + filename string through an isolated NSPasteboard. */
bool macos_test_pasteboard_file_url_roundtrip(const char *file_path, char *out_path, size_t out_cap);
#endif

/* Callback polled by the updater before swapping installed files on disk. */
typedef bool (*app_updater_abort_fn)(void *user);

/* Resolve HTTP(S) redirects via HEAD and write the final URL. */
bool app_http_resolve_redirect(const char *url, char *final_url, size_t capacity,
                               app_updater_abort_fn should_abort, void *abort_user,
                               char *err, size_t err_cap);

/* Download an HTTP(S) resource to dest_path, enforcing max_bytes and polling should_abort. */
bool app_http_download_file(const char *url, const char *dest_path, size_t max_bytes,
                            app_updater_abort_fn should_abort, void *abort_user);

typedef struct {
    int status_code;      /* HTTP status code (e.g. 200, 201, 401), or 0 on transport error */
    char *body;           /* NUL-terminated response body (caller frees with free()) */
    size_t body_len;
    char error[256];      /* Transport/validation error message when status_code == 0 */
} app_http_response;

/* Perform an HTTPS request (GET or POST) with optional Bearer token and request body.
 * Refuses non-HTTPS URLs, private/local network hosts, HTTPS->HTTP downgrades, and
 * cross-host Authorization forwarding. Returns true when an HTTP response was received. */
bool app_http_https_request(const char *method,
                            const char *url,
                            const char *bearer_token,
                            const char *accept_header,
                            const char *content_type,
                            const char *req_body,
                            size_t req_body_len,
                            size_t max_response_bytes,
                            app_updater_abort_fn should_abort,
                            void *abort_user,
                            app_http_response *out);

/* Decode a local image file (PNG, JPEG, WebP, GIF, BMP, TIFF, HEIC, AVIF, ...) into straight
 * RGBA8 pixels (caller frees *out_rgba), scaling down to max_dim when > 0. */
bool app_image_decode_file_rgba(const char *path, int max_dim,
                                unsigned char **out_rgba, int *out_w, int *out_h);

/* True when the running installation can be updated in place. */
bool app_updater_can_self_update(void);

/* Download, extract, and atomically replace the running app on disk. */
bool app_updater_install_release(const char *repo, const char *tag,
                                 char *relaunch_path, size_t relaunch_cap,
                                 app_updater_abort_fn should_abort, void *abort_user,
                                 char *err, size_t err_cap);

#ifdef _WIN32
/* Spawn a detached helper that waits for this process to exit, swaps the staged
 * executable from relaunch_path's staging directory, and relaunches with quoted_args. */
bool app_updater_win32_relaunch_argv(const char *relaunch_path, const char *quoted_args);
#else
/* Resolve the executable binary to execv() from an install_release relaunch_path
 * (e.g. Contents/MacOS/<CFBundleExecutable> inside a macOS .app bundle). */
bool app_updater_resolve_relaunch_exe(const char *relaunch_path, char *exe_path, size_t cap);
#endif

#ifdef __APPLE__
/* Verify staged_bundle's code signature against installed_bundle's signing identity. */
bool macos_updater_verify_bundle_signature(const char *installed_bundle,
                                           const char *staged_bundle,
                                           bool *out_has_cert_identity,
                                           app_updater_abort_fn should_abort,
                                           void *abort_user,
                                           char *err, size_t err_cap);
#endif

#endif
