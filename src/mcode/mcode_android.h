#ifndef MCODE_ANDROID_H
#define MCODE_ANDROID_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    MCODE_ANDROID_MAX_DEVICES = 16,
    MCODE_ANDROID_MAX_AVDS = 32,
    MCODE_ANDROID_MAX_SYSIMGS = 32,
    MCODE_ANDROID_LOGCAT_CAP = 400,
    MCODE_ANDROID_SERIAL_MAX = 96,
    MCODE_ANDROID_NAME_MAX = 128,
    MCODE_ANDROID_ERR_MAX = 256,
};

typedef enum {
    MCODE_ANDROID_DEV_ONLINE = 0,
    MCODE_ANDROID_DEV_OFFLINE,
    MCODE_ANDROID_DEV_UNAUTHORIZED,
    MCODE_ANDROID_DEV_BOOTING,
} mcode_android_dev_state;

typedef struct {
    char serial[MCODE_ANDROID_SERIAL_MAX];
    char model[MCODE_ANDROID_NAME_MAX];
    char avd_name[MCODE_ANDROID_NAME_MAX];
    mcode_android_dev_state state;
    bool is_emulator;
} mcode_android_device;

typedef struct {
    char name[MCODE_ANDROID_NAME_MAX];
    char display_name[MCODE_ANDROID_NAME_MAX];
} mcode_android_avd;

typedef struct {
    char api[48];
    char tag[64];
    char abi[32];
    char rel_sysdir[256];
    char label[128];
    bool has_playstore;
} mcode_android_sysimg;

typedef struct {
    const char *id;
    const char *label;
    const char *skin_name;
    int width;
    int height;
    int density;
    int ram_mb;
} mcode_android_device_preset;

typedef struct {
    uint64_t seq;
    int pid;
    char level; /* 'V', 'D', 'I', 'W', 'E', 'F' */
    char time_str[20];
    char tag[48];
    char msg[256];
} mcode_android_log_entry;

typedef struct {
    bool has_adb;
    bool has_emulator;
    char adb_path[1024];
    char emulator_path[1024];
    char sdk_root[1024];

    mcode_android_device devices[MCODE_ANDROID_MAX_DEVICES];
    int device_count;
    mcode_android_avd avds[MCODE_ANDROID_MAX_AVDS];
    int avd_count;

    char selected_serial[MCODE_ANDROID_SERIAL_MAX];
    bool refreshing;
    bool launching;
    char launching_avd[MCODE_ANDROID_NAME_MAX];
    bool stopping;
    char stopping_serial[MCODE_ANDROID_SERIAL_MAX];
    bool paused;
    bool connected;
    bool using_grpc;
    bool has_frame;
    int device_w;
    int device_h;
    int frame_w;
    int frame_h;
    int screen_rotation; /* 0=portrait, 1=landscape, 2=rev-portrait, 3=rev-landscape */
    int corner_radii[4]; /* TL, TR, BR, BL in natural display pixels (0 = square) */
    uint64_t frame_gen;
    uint64_t discover_gen;
    float fps;
    int rotation; /* 0..3 user_rotation tracked locally */
    char error[MCODE_ANDROID_ERR_MAX];

    /* Async APK installation / media copy / ADB tool status */
    bool apk_installing;
    bool media_copying;
    bool adb_tool_busy;
    char apk_status[MCODE_ANDROID_ERR_MAX];
    bool apk_status_ok;
    uint64_t apk_status_seq;

    /* Async debug app build/install/launch run status */
    bool app_running;
    char app_run_stage[128];
    char app_run_status[MCODE_ANDROID_ERR_MAX];
    bool app_run_status_ok;
    bool app_run_cancelled;
    uint64_t app_run_status_seq;

    /* Async signed release AAB build status */
    bool aab_building;
    char aab_build_stage[128];
    char aab_build_status[MCODE_ANDROID_ERR_MAX];
    char aab_built_path[1024];
    bool aab_build_ok;
    uint64_t aab_build_seq;

    /* Live logcat stream status */
    bool logcat_enabled;
    bool logcat_paused;
    bool logcat_running;
    int logcat_count;
    uint64_t logcat_gen;
    char logcat_app_id[192];
    int logcat_app_pid;
} mcode_android_snapshot;

typedef struct mcode_android_mgr mcode_android_mgr;

/* Pure helpers (exposed for unit tests) */
bool mcode_android_resolve_tools(char *adb_out, size_t adb_cap,
                                 char *emu_out, size_t emu_cap);
bool mcode_android_resolve_tools_ex(const char *custom_sdk,
                                    char *adb_out, size_t adb_cap,
                                    char *emu_out, size_t emu_cap,
                                    char *sdk_root_out, size_t sdk_root_cap);
int mcode_android_parse_devices(const char *text, mcode_android_device *out, int max_out);
int mcode_android_parse_avds(const char *text, mcode_android_avd *out, int max_out);
bool mcode_android_parse_rounded_corners(const char *dumpsys_text, int out_radii[4]);
bool mcode_android_parse_logcat_line(const char *line, mcode_android_log_entry *out);
int mcode_android_parse_pid_list(const char *text);
bool mcode_android_extract_last_crash(const mcode_android_log_entry *entries, int count,
                                      char *out, size_t cap);
bool mcode_android_decode_screencap(const unsigned char *data, size_t len,
                                    unsigned char **out_rgba,
                                    int *out_frame_w, int *out_frame_h,
                                    int *out_device_w, int *out_device_h);
typedef enum {
    MCODE_ANDROID_MEDIA_NONE = 0,
    MCODE_ANDROID_MEDIA_IMAGE,
    MCODE_ANDROID_MEDIA_VIDEO,
    MCODE_ANDROID_MEDIA_AUDIO,
} mcode_android_media_kind;

typedef enum {
    MCODE_ANDROID_PROJ_NONE = 0,
    MCODE_ANDROID_PROJ_GRADLE,
    MCODE_ANDROID_PROJ_FLUTTER,
    MCODE_ANDROID_PROJ_REACT_NATIVE,
    MCODE_ANDROID_PROJ_EXPO,
    MCODE_ANDROID_PROJ_CAPACITOR,
} mcode_android_project_kind;

typedef enum {
    MCODE_ANDROID_SHELL_POSIX = 0,
    MCODE_ANDROID_SHELL_POWERSHELL,
    MCODE_ANDROID_SHELL_CMD,
} mcode_android_shell_kind;

bool mcode_android_escape_input_text(const char *utf8, char *out, size_t cap);
mcode_android_project_kind mcode_android_detect_project(const char *root);
bool mcode_android_is_project_dir(const char *root);
bool mcode_android_read_local_sdk_dir(const char *gradle_root, char *out, size_t cap);
typedef struct {
    char store_path[1024];
    char store_pass[128];
    char key_alias[128];
    char key_pass[128];
} mcode_android_signing;

#define MCODE_ANDROID_MAX_ALIASES 32

bool mcode_android_resolve_java_home(char *out, size_t cap);
bool mcode_android_resolve_keytool(char *out, size_t cap);
int mcode_android_parse_keytool_aliases(const char *output,
                                        char (*out_aliases)[128], int max_aliases);
bool mcode_android_list_keystore_aliases(const char *store_path, const char *project_root,
                                         const char *store_pass,
                                         char (*out_aliases)[128], int max_aliases,
                                         int *out_count, char *err, size_t err_cap);
bool mcode_android_verify_signing(const mcode_android_signing *signing,
                                  const char *project_root,
                                  char *resolved_path_out, size_t resolved_cap,
                                  bool *out_missing_java,
                                  char *err, size_t err_cap);
bool mcode_android_create_keystore(const char *store_path, const char *store_pass,
                                   const char *key_alias, const char *key_pass,
                                   const char *common_name, const char *org_name,
                                   int validity_years,
                                   char *err, size_t err_cap);
bool mcode_android_find_debug_apk(const char *gradle_root, const char *module,
                                  const char *preferred_abi,
                                  char *apk_out, size_t apk_cap,
                                  char *app_id_out, size_t app_id_cap);
bool mcode_android_parse_resolved_activity(const char *output, const char *app_id,
                                           char *out, size_t cap);
bool mcode_android_install_output_ok(const char *output);
bool mcode_android_launch_output_ok(const char *output);
bool mcode_android_detect_app_id(const char *root, char *out, size_t cap);
bool mcode_android_build_run_cmd(const char *root, mcode_android_project_kind kind,
                                 const char *serial, const char *adb_path,
                                 const char *sdk_root, mcode_android_shell_kind shell,
                                 char *out, size_t cap);
bool mcode_android_build_aab_cmd(const char *root, mcode_android_project_kind kind,
                                 const char *sdk_root, const char *java_home,
                                 mcode_android_shell_kind shell,
                                 char *out, size_t cap);
bool mcode_android_find_release_aab(const char *project_root,
                                    char *aab_out, size_t aab_cap);
typedef enum {
    MCODE_ANDROID_TOOL_FORCE_STOP = 0,
    MCODE_ANDROID_TOOL_CLEAR_DATA,
    MCODE_ANDROID_TOOL_UNINSTALL,
    MCODE_ANDROID_TOOL_APP_INFO,
    MCODE_ANDROID_TOOL_TOGGLE_DARK_MODE,
    MCODE_ANDROID_TOOL_RESTART_ADB,
} mcode_android_adb_tool;

int mcode_android_parse_night_mode(const char *output);
bool mcode_android_is_package_path(const char *path);
mcode_android_media_kind mcode_android_media_kind_for_path(const char *path);
const char *mcode_android_media_target_dir(mcode_android_media_kind kind);

/* AVD discovery & creation (works without avdmanager / Java) */
const mcode_android_device_preset *mcode_android_device_presets(int *out_count);
bool mcode_android_resolve_avd_home(char *out, size_t cap);
int mcode_android_list_sysimgs(const char *sdk_root, mcode_android_sysimg *out, int max_out);
bool mcode_android_create_avd(mcode_android_mgr *mgr, const char *sdk_root,
                              const char *display_name, const mcode_android_sysimg *sysimg,
                              int preset_idx, char *out_avd_id, size_t id_cap,
                              char *err, size_t err_cap);

/* Lifecycle */
mcode_android_mgr *mcode_android_create(void);
void mcode_android_set_wakeup(mcode_android_mgr *mgr, void *native_win, const char *backend);
void mcode_android_begin_shutdown(mcode_android_mgr *mgr);
void mcode_android_destroy(mcode_android_mgr *mgr);

/* Control (non-blocking, thread-safe) */
void mcode_android_set_sdk_path(mcode_android_mgr *mgr, const char *sdk_path);
void mcode_android_set_active(mcode_android_mgr *mgr, bool active);
void mcode_android_set_paused(mcode_android_mgr *mgr, bool paused);
void mcode_android_set_viewport_hint(mcode_android_mgr *mgr, int px_w, int px_h);
void mcode_android_refresh(mcode_android_mgr *mgr);
void mcode_android_select_device(mcode_android_mgr *mgr, const char *serial);
void mcode_android_launch_avd(mcode_android_mgr *mgr, const char *avd_name);
void mcode_android_stop_emulator(mcode_android_mgr *mgr, const char *serial);
void mcode_android_stop_emulators(mcode_android_mgr *mgr);
void mcode_android_clear_error(mcode_android_mgr *mgr);

/* Async APK / XAPK installation, media copy, ADB tools & Gradle debug run (non-blocking) */
bool mcode_android_install_apk(mcode_android_mgr *mgr, const char *apk_path);
bool mcode_android_push_media(mcode_android_mgr *mgr, const char *const *paths, int count);
bool mcode_android_run_adb_tool(mcode_android_mgr *mgr, mcode_android_adb_tool tool,
                                const char *app_id);
bool mcode_android_run_debug(mcode_android_mgr *mgr, const char *project_root);
void mcode_android_cancel_run(mcode_android_mgr *mgr);
char *mcode_android_copy_run_error_log(mcode_android_mgr *mgr);
bool mcode_android_build_aab(mcode_android_mgr *mgr, const char *project_id,
                             const char *project_root, mcode_android_project_kind kind,
                             const mcode_android_signing *signing);
void mcode_android_cancel_aab(mcode_android_mgr *mgr);
char *mcode_android_copy_aab_error_log(mcode_android_mgr *mgr);
bool mcode_android_take_aab_result(mcode_android_mgr *mgr, uint64_t *io_seen_seq,
                                   bool *out_ok, bool *out_signing_err,
                                   bool *out_cancelled,
                                   char *out_project_id, size_t pid_cap,
                                   char *out_aab_path, size_t aab_cap,
                                   char *out_status, size_t status_cap,
                                   mcode_android_signing *out_signing);

/* Live Logcat streaming */
void mcode_android_set_logcat_enabled(mcode_android_mgr *mgr, bool enabled);
void mcode_android_set_logcat_paused(mcode_android_mgr *mgr, bool paused);
void mcode_android_set_logcat_app(mcode_android_mgr *mgr, const char *app_id);
void mcode_android_clear_logcat(mcode_android_mgr *mgr);
int mcode_android_copy_logcat(mcode_android_mgr *mgr, mcode_android_log_entry *out,
                              int max_out, uint64_t *out_gen);

/* Live real-time touch stream (natural device panel coordinates, <1ms via gRPC) */
void mcode_android_touch_down(mcode_android_mgr *mgr, int x, int y);
void mcode_android_touch_move(mcode_android_mgr *mgr, int x, int y);
void mcode_android_touch_up(mcode_android_mgr *mgr, int x, int y);

/* Input commands (queued asynchronously to the selected online device) */
void mcode_android_send_tap(mcode_android_mgr *mgr, int x, int y);
void mcode_android_send_swipe(mcode_android_mgr *mgr, int x1, int y1, int x2, int y2, int duration_ms);
void mcode_android_send_keyevent(mcode_android_mgr *mgr, int keycode);
void mcode_android_send_text(mcode_android_mgr *mgr, const char *utf8);
void mcode_android_toggle_rotation(mcode_android_mgr *mgr);

/* Read current state snapshot and optionally copy the latest RGBA frame when gen differs.
 * Returns true if *out_rgba was filled with a newly allocated buffer (caller frees). */
void mcode_android_get_snapshot(mcode_android_mgr *mgr, mcode_android_snapshot *out);
bool mcode_android_copy_frame(mcode_android_mgr *mgr, uint64_t known_gen,
                              unsigned char **out_rgba, int *out_w, int *out_h,
                              int *out_device_w, int *out_device_h, uint64_t *out_gen);

#endif
