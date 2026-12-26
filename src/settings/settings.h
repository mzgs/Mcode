#ifndef APP_SETTINGS_H
#define APP_SETTINGS_H

#include <cui/cui.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define APP_KEYBINDING_COMMAND_PALETTE "command_palette"

enum {
    WINDOW_WIDTH_MIN = 360,
    WINDOW_WIDTH_MAX = 8192,
    WINDOW_HEIGHT_MIN = 280,
    WINDOW_HEIGHT_MAX = 8192,
    APP_CONFLICT_NONE = -1,
    APP_CONFLICT_SETTINGS = -2,
    APP_MAX_KEYBINDINGS = 64,
    APP_KEYBINDING_ID_MAX = 64,
    APP_KEYBINDING_LABEL_MAX = 96,
    APP_CLI_PATH_MAX = 512,
    APP_GITHUB_TOKEN_MAX = 512,
    APP_MODEL_NAME_MAX = 96,
    APP_EFFORT_NAME_MAX = 32,
    APP_SIDEBAR_MAX_THREADS_MIN = 1,
    APP_SIDEBAR_MAX_THREADS_MAX = 50,
    APP_SIDEBAR_MAX_THREADS_DEFAULT = 3,
};

#define FONT_SCALE_MIN 0.85f
#define FONT_SCALE_MAX 1.35f

typedef enum {
    APP_AGENT_CLAUDE = 0,
    APP_AGENT_CODEX,
    APP_AGENT_AGY,
    APP_AGENT_COUNT
} app_agent_kind;

typedef enum {
    APP_TEXT_GEN_FOLLOW_THREAD = 0,
    APP_TEXT_GEN_CLAUDE,
    APP_TEXT_GEN_CODEX,
    APP_TEXT_GEN_AGY,
    APP_TEXT_GEN_COUNT
} app_text_gen_agent;

static inline bool app_text_gen_to_agent(app_text_gen_agent mode, app_agent_kind *out) {
    if (mode == APP_TEXT_GEN_CLAUDE) { if (out) *out = APP_AGENT_CLAUDE; return true; }
    if (mode == APP_TEXT_GEN_CODEX)  { if (out) *out = APP_AGENT_CODEX;  return true; }
    if (mode == APP_TEXT_GEN_AGY)    { if (out) *out = APP_AGENT_AGY;    return true; }
    return false;
}

static inline app_text_gen_agent app_agent_to_text_gen(app_agent_kind agent) {
    if (agent == APP_AGENT_CLAUDE) return APP_TEXT_GEN_CLAUDE;
    if (agent == APP_AGENT_CODEX)  return APP_TEXT_GEN_CODEX;
    if (agent == APP_AGENT_AGY)    return APP_TEXT_GEN_AGY;
    return APP_TEXT_GEN_FOLLOW_THREAD;
}

typedef enum {
    APP_PERM_SUPERVISED = 0,
    APP_PERM_ACCEPT_EDITS,
    APP_PERM_FULL_ACCESS,
    APP_PERM_PLAN,
    APP_PERM_COUNT
} app_permission_mode;

typedef enum {
    APP_BUSY_SUBMIT_QUEUE = 0,
    APP_BUSY_SUBMIT_STEER,
    APP_BUSY_SUBMIT_COUNT
} app_busy_submit_mode;

typedef enum {
    APP_EDITOR_AUTO = 0,
    APP_EDITOR_VSCODE,
    APP_EDITOR_CURSOR,
    APP_EDITOR_ZED,
    APP_EDITOR_NEOVIM,
    APP_EDITOR_CUSTOM,
    APP_EDITOR_COUNT
} app_external_editor;

typedef enum {
    APP_THEME_SYSTEM = 0,
    APP_THEME_LIGHT,
    APP_THEME_DARK,
    APP_THEME_TOKYO_NIGHT,
    APP_THEME_CATPPUCCIN_MOCHA,
    APP_THEME_DRACULA,
    APP_THEME_NORD,
    APP_THEME_GRUVBOX_DARK,
    APP_THEME_ONE_DARK,
    APP_THEME_SOLARIZED_DARK,
    APP_THEME_CATPPUCCIN_LATTE,
    APP_THEME_SOLARIZED_LIGHT,
    APP_THEME_COUNT
} app_theme_mode;

typedef struct {
    char id[APP_KEYBINDING_ID_MAX];
    char label[APP_KEYBINDING_LABEL_MAX];
    cui_key_combo combo;
    cui_key_combo default_combo;
} app_keybinding;

typedef struct {
    char id[APP_KEYBINDING_ID_MAX];
    cui_key_combo combo;
} app_deferred_keybinding;

typedef struct {
    /* Mcode agent & workflow preferences. */
    struct {
        app_agent_kind default_agent;
        app_busy_submit_mode busy_submit_mode;
        app_permission_mode default_permission_mode;
        bool auto_approve_permissions;
        bool notify_when_unfocused;
        bool notify_sound;
        bool keep_awake_while_running;
        bool project_collapse_caret_only;
        bool always_show_change_counts;
        int sidebar_max_threads;
        bool status_bar_providers[APP_AGENT_COUNT];
        char claude_bin[APP_CLI_PATH_MAX];
        char codex_bin[APP_CLI_PATH_MAX];
        char agy_bin[APP_CLI_PATH_MAX];
        char default_claude_model[APP_MODEL_NAME_MAX];
        char default_codex_model[APP_MODEL_NAME_MAX];
        char default_agy_model[APP_MODEL_NAME_MAX];
        char default_claude_effort[APP_EFFORT_NAME_MAX];
        char default_codex_effort[APP_EFFORT_NAME_MAX];
        app_text_gen_agent text_gen_agent;
        char text_gen_model[APP_MODEL_NAME_MAX];
        char text_gen_effort[APP_EFFORT_NAME_MAX];
        char custom_instructions[2048];
        char env_vars[2048];
        char mcp_config_path[APP_CLI_PATH_MAX];
        char android_sdk_path[APP_CLI_PATH_MAX];
        char github_token[APP_GITHUB_TOKEN_MAX];
        app_external_editor external_editor;
        char external_editor_cmd[APP_CLI_PATH_MAX];
        bool remote_enabled;
        char remote_relay_url[256];
        char remote_relay_key[128];
        char remote_worker_name[96];
    } mcode;

    /* Persisted appearance preferences. */
    struct {
        app_theme_mode theme_mode;
        cui_accent accent;
        float font_scale;
        bool reduced_motion;
    } appearance;

    /* Persisted window geometry and fullscreen state. */
    struct {
        bool has_pos;
        int x;
        int y;
        int width;
        int height;
        bool fullscreen;
    } window;

    /* Persisted update preferences. */
    struct {
        bool check_on_startup;
        int64_t last_checked;
    } updates;

    /* Configurable action keybindings (built-in + app-registered). */
    app_keybinding keybindings[APP_MAX_KEYBINDINGS];
    int keybinding_count;

    /* Internal: keybindings loaded from settings.json before actions register. */
    app_deferred_keybinding deferred_keybindings[APP_MAX_KEYBINDINGS];
    int deferred_keybinding_count;
    bool defer_unknown_keybindings;
} app_settings;

/* A NULL path uses the app's per-user ~/.mcode/settings.json. */
bool app_settings_load(app_settings *settings, const char *path);
bool app_settings_save(const app_settings *settings, const char *path);
bool app_settings_dir(char *out, size_t capacity, const char *path, bool create);

static inline app_permission_mode app_settings_effective_perm_mode(const app_settings *settings) {
    if (!settings) return APP_PERM_ACCEPT_EDITS;
    if (settings->mcode.auto_approve_permissions) return APP_PERM_FULL_ACCESS;
    app_permission_mode mode = settings->mcode.default_permission_mode;
    return (mode >= 0 && mode < APP_PERM_COUNT) ? mode : APP_PERM_ACCEPT_EDITS;
}

static inline int app_settings_sidebar_max_threads(const app_settings *settings) {
    if (!settings) return APP_SIDEBAR_MAX_THREADS_DEFAULT;
    int n = settings->mcode.sidebar_max_threads;
    if (n < APP_SIDEBAR_MAX_THREADS_MIN || n > APP_SIDEBAR_MAX_THREADS_MAX)
        return APP_SIDEBAR_MAX_THREADS_DEFAULT;
    return n;
}

/* Register a keybinding (reusing any deferred combo loaded from settings.json).
 * Returns its index in settings->keybindings, or -1 on invalid input / full table. */
int app_settings_register_keybinding(app_settings *settings, const char *id,
                                     const char *label, cui_key_combo default_combo);
int app_settings_find_keybinding(const app_settings *settings, const char *id);
void app_settings_reset_keybindings(app_settings *settings);

/* Keybinding conflict detection.
 * Returns another conflicting keybinding index, APP_CONFLICT_SETTINGS if it
 * matches a reserved built-in shortcut, or APP_CONFLICT_NONE. */
int app_keybinding_conflict(const app_settings *settings, int index);

#endif
