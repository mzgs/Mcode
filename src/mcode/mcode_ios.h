#ifndef MCODE_IOS_H
#define MCODE_IOS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    MCODE_IOS_MAX_DEVICES = 48,
    MCODE_IOS_LOG_CAP = 400,
    MCODE_IOS_UDID_MAX = 64,
    MCODE_IOS_NAME_MAX = 128,
    MCODE_IOS_RUNTIME_MAX = 64,
    MCODE_IOS_ERR_MAX = 256,
};

typedef enum {
    MCODE_IOS_DEV_SHUTDOWN = 0,
    MCODE_IOS_DEV_BOOTING,
    MCODE_IOS_DEV_BOOTED,
} mcode_ios_dev_state;

typedef enum {
    MCODE_IOS_APPEARANCE_UNKNOWN = 0,
    MCODE_IOS_APPEARANCE_LIGHT,
    MCODE_IOS_APPEARANCE_DARK,
} mcode_ios_appearance;

typedef enum {
    MCODE_IOS_PROJ_NONE = 0,
    MCODE_IOS_PROJ_XCODE,
    MCODE_IOS_PROJ_FLUTTER,
    MCODE_IOS_PROJ_REACT_NATIVE,
    MCODE_IOS_PROJ_EXPO,
    MCODE_IOS_PROJ_CAPACITOR,
} mcode_ios_project_kind;

typedef struct {
    char udid[MCODE_IOS_UDID_MAX];
    char name[MCODE_IOS_NAME_MAX];
    char runtime[MCODE_IOS_RUNTIME_MAX];
    mcode_ios_dev_state state;
    bool is_available;
} mcode_ios_device;

typedef struct {
    uint64_t seq;
    char level; /* 'D', 'I', 'W', 'E', 'F' */
    char time_str[20];
    char process[48];
    char msg[256];
} mcode_ios_log_entry;

typedef struct {
    bool has_simctl;
    char xcrun_path[1024];

    mcode_ios_device devices[MCODE_IOS_MAX_DEVICES];
    int device_count;

    char selected_udid[MCODE_IOS_UDID_MAX];
    bool refreshing;
    bool booting;
    char booting_name[MCODE_IOS_NAME_MAX];
    bool launching;
    bool building;
    bool stopping;
    char stopping_udid[MCODE_IOS_UDID_MAX];
    bool paused;
    bool connected;
    bool using_native;
    bool has_hid;
    bool has_frame;
    int device_w;
    int device_h;
    int frame_w;
    int frame_h;
    uint64_t frame_gen;
    uint64_t discover_gen;
    float fps;
    mcode_ios_appearance appearance;
    char error[MCODE_IOS_ERR_MAX];

    bool tool_busy;
    char status_msg[MCODE_IOS_ERR_MAX];
    bool status_ok;
    uint64_t status_seq;

    /* Async app build/install/launch run status */
    char app_run_stage[128];
    char app_run_status[MCODE_IOS_ERR_MAX];
    bool app_run_status_ok;
    uint64_t app_run_status_seq;

    char fallback_workdir[1024];
    uint64_t fallback_seq;

    bool log_enabled;
    bool log_paused;
    bool log_running;
    int log_count;
    uint64_t log_gen;
    char log_app_name[128];
    char log_bundle_id[256];
} mcode_ios_snapshot;

typedef struct mcode_ios_mgr mcode_ios_mgr;

/* Pure helpers (cross-platform, exposed for unit tests) */
bool mcode_ios_resolve_tools(char *xcrun_out, size_t xcrun_cap);
bool mcode_ios_parse_runtime_label(const char *runtime_id, char *out, size_t cap);
int mcode_ios_parse_devices_json(const char *json, size_t len,
                                 mcode_ios_device *out, int max_out);
bool mcode_ios_parse_log_line(const char *line, mcode_ios_log_entry *out);
bool mcode_ios_extract_last_crash(const mcode_ios_log_entry *entries, int count,
                                  char *out, size_t cap);
mcode_ios_appearance mcode_ios_parse_appearance(const char *text);
mcode_ios_project_kind mcode_ios_detect_project(const char *root);
bool mcode_ios_is_project_dir(const char *root);
bool mcode_ios_detect_app_target(const char *root,
                                 char *process_out, size_t process_cap,
                                 char *bundle_id_out, size_t bundle_id_cap);
bool mcode_ios_build_log_predicate(const char *process_name, const char *bundle_id,
                                   char *out, size_t cap);
bool mcode_ios_build_run_cmd(const char *root, mcode_ios_project_kind kind,
                             const char *udid, char *out, size_t cap);
bool mcode_ios_build_run_cmd_ex(const char *root, mcode_ios_project_kind kind,
                                const char *udid, bool already_booted, bool force_rebuild,
                                char *out, size_t cap);
uint64_t mcode_ios_fingerprint_tree(const char *root, bool skip_build_dirs);
uint64_t mcode_ios_fingerprint_layout(const char *root, bool skip_build_dirs);
void mcode_ios_invalidate_run_cache(const char *root);
bool mcode_ios_can_fast_relaunch(const char *root, const char *udid,
                                 char *app_path_out, size_t app_path_cap,
                                 char *bundle_id_out, size_t bundle_id_cap,
                                 bool *out_needs_install);
bool mcode_ios_is_app_bundle(const char *path);
bool mcode_ios_is_media_path(const char *path);
bool mcode_ios_ascii_to_hid(unsigned char ch, uint32_t *out_usage, bool *out_shift);
void mcode_ios_map_point(float rx, float ry, float rw, float rh,
                         float px, float py, float *out_nx, float *out_ny);

/* Lifecycle */
mcode_ios_mgr *mcode_ios_create(void);
void mcode_ios_set_wakeup(mcode_ios_mgr *mgr, void *native_win, const char *backend);
void mcode_ios_begin_shutdown(mcode_ios_mgr *mgr);
void mcode_ios_destroy(mcode_ios_mgr *mgr);

/* Control (non-blocking, thread-safe) */
void mcode_ios_set_active(mcode_ios_mgr *mgr, bool active);
void mcode_ios_set_paused(mcode_ios_mgr *mgr, bool paused);
void mcode_ios_set_viewport_hint(mcode_ios_mgr *mgr, int px_w, int px_h);
void mcode_ios_refresh(mcode_ios_mgr *mgr);
void mcode_ios_select_device(mcode_ios_mgr *mgr, const char *udid);
bool mcode_ios_boot_device(mcode_ios_mgr *mgr, const char *udid);
bool mcode_ios_shutdown_device(mcode_ios_mgr *mgr, const char *udid);
void mcode_ios_stop_simulators(mcode_ios_mgr *mgr);
bool mcode_ios_toggle_appearance(mcode_ios_mgr *mgr);
bool mcode_ios_open_simulator_app(mcode_ios_mgr *mgr);
bool mcode_ios_open_url(mcode_ios_mgr *mgr, const char *url);
bool mcode_ios_install_app(mcode_ios_mgr *mgr, const char *app_path);
bool mcode_ios_try_fast_relaunch(mcode_ios_mgr *mgr, const char *root, const char *udid);
char *mcode_ios_copy_run_error_log(mcode_ios_mgr *mgr);
bool mcode_ios_add_media(mcode_ios_mgr *mgr, const char *const *paths, int count);
void mcode_ios_clear_error(mcode_ios_mgr *mgr);

/* Real-time HID input (<1ms via SimulatorKit when connected) */
void mcode_ios_touch_down(mcode_ios_mgr *mgr, float nx, float ny);
void mcode_ios_touch_move(mcode_ios_mgr *mgr, float nx, float ny);
void mcode_ios_touch_up(mcode_ios_mgr *mgr, float nx, float ny);
void mcode_ios_press_home(mcode_ios_mgr *mgr);
void mcode_ios_press_lock(mcode_ios_mgr *mgr);
void mcode_ios_send_key(mcode_ios_mgr *mgr, uint32_t hid_usage, bool shift);
void mcode_ios_send_text(mcode_ios_mgr *mgr, const char *utf8);

/* Live iOS Simulator log streaming */
void mcode_ios_set_log_enabled(mcode_ios_mgr *mgr, bool enabled);
void mcode_ios_set_log_paused(mcode_ios_mgr *mgr, bool paused);
void mcode_ios_set_log_app(mcode_ios_mgr *mgr, const char *process_name, const char *bundle_id);
bool mcode_ios_get_console_pty(mcode_ios_mgr *mgr, const char *process_name,
                               char *out, size_t cap);
void mcode_ios_clear_log(mcode_ios_mgr *mgr);
int mcode_ios_copy_log(mcode_ios_mgr *mgr, mcode_ios_log_entry *out,
                       int max_out, uint64_t *out_gen);

/* Snapshot & decoded RGBA frame */
void mcode_ios_get_snapshot(mcode_ios_mgr *mgr, mcode_ios_snapshot *out);
bool mcode_ios_copy_frame(mcode_ios_mgr *mgr, uint64_t known_gen,
                          unsigned char **out_rgba, int *out_w, int *out_h,
                          int *out_device_w, int *out_device_h, uint64_t *out_gen);

#endif /* MCODE_IOS_H */
