#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#include <process.h>
#define getpid _getpid
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

static int g_failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define CHECK_STR(got, want) do { \
    const char *_g = (got); \
    const char *_w = (want); \
    if (!_g || !_w || strcmp(_g, _w) != 0) { \
        fprintf(stderr, "FAIL %s:%d: got '%s', want '%s'\n", \
                __FILE__, __LINE__, _g ? _g : "(null)", _w ? _w : "(null)"); \
        g_failures++; \
    } \
} while (0)

int main(void) {
    const char *tmp = getenv("TMPDIR");
#ifdef _WIN32
    if (!tmp || !tmp[0]) tmp = getenv("TEMP");
    if (!tmp || !tmp[0]) tmp = ".";
#else
    if (!tmp || !tmp[0]) tmp = "/tmp";
#endif
    char path[1024];
    snprintf(path, sizeof path, "%s/mcode-settings-test-%d/settings.json", tmp, (int)getpid());

    app_settings s;
    memset(&s, 0, sizeof s);
    s.mcode.default_agent = APP_AGENT_CODEX;
    s.mcode.busy_submit_mode = APP_BUSY_SUBMIT_STEER;
    s.mcode.auto_approve_permissions = true;
    s.mcode.notify_when_unfocused = true;
    s.mcode.notify_sound = false;
    snprintf(s.mcode.claude_bin, sizeof s.mcode.claude_bin, "/usr/local/bin/claude");
    snprintf(s.mcode.custom_instructions, sizeof s.mcode.custom_instructions, "Be concise.");
    snprintf(s.mcode.env_vars, sizeof s.mcode.env_vars, "DEBUG=1\nFOO=bar");
    snprintf(s.mcode.mcp_config_path, sizeof s.mcode.mcp_config_path, "/etc/mcp.json");
    s.appearance.theme_mode = APP_THEME_TOKYO_NIGHT;
    s.appearance.accent = CUI_ACCENT_BLUE;
    s.appearance.font_scale = 1.15f;
    s.window.width = 1440;
    s.window.height = 900;

    int kb0 = app_settings_register_keybinding(&s, "quick_open", "Quick Open",
                                               (cui_key_combo){ CUI_MOD_PRIMARY, CUI_KEY_P });
    int kb1 = app_settings_register_keybinding(&s, "search", "Search",
                                               (cui_key_combo){ CUI_MOD_PRIMARY, CUI_KEY_P });
    CHECK(kb0 == 0 && kb1 == 1);
    CHECK(app_keybinding_conflict(&s, kb0) == kb1);
    s.keybindings[kb1].combo = (cui_key_combo){ CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_G };
    CHECK(app_keybinding_conflict(&s, kb0) == APP_CONFLICT_NONE);

    CHECK(app_settings_save(&s, path));

    app_settings loaded;
    memset(&loaded, 0, sizeof loaded);
    loaded.defer_unknown_keybindings = true;
    CHECK(app_settings_load(&loaded, path));
    CHECK(loaded.mcode.default_agent == APP_AGENT_CODEX);
    CHECK(loaded.mcode.busy_submit_mode == APP_BUSY_SUBMIT_STEER);
    CHECK(loaded.mcode.auto_approve_permissions);
    CHECK(loaded.mcode.notify_when_unfocused);
    CHECK(!loaded.mcode.notify_sound);
    CHECK_STR(loaded.mcode.claude_bin, "/usr/local/bin/claude");
    CHECK_STR(loaded.mcode.custom_instructions, "Be concise.");
    CHECK_STR(loaded.mcode.env_vars, "DEBUG=1\nFOO=bar");
    CHECK_STR(loaded.mcode.mcp_config_path, "/etc/mcp.json");
    CHECK(loaded.appearance.theme_mode == APP_THEME_TOKYO_NIGHT);
    CHECK(loaded.window.width == 1440 && loaded.window.height == 900);

    /* Deferred keybinding should survive an intermediate save before registration */
    CHECK(app_settings_save(&loaded, path));

    app_settings loaded2;
    memset(&loaded2, 0, sizeof loaded2);
    loaded2.defer_unknown_keybindings = true;
    CHECK(app_settings_load(&loaded2, path));
    int r = app_settings_register_keybinding(&loaded2, "search", "Search",
                                             (cui_key_combo){ CUI_MOD_PRIMARY, CUI_KEY_F });
    CHECK(r == 0);
    CHECK(loaded2.keybindings[r].combo.key == CUI_KEY_G);

    /* Reserved shortcut check: Cmd+, is reserved for Settings; Cmd+W is allowed (Close Tab) */
    int kb_set = app_settings_register_keybinding(&loaded2, "open_settings_clash", "Settings Clash",
                                                  (cui_key_combo){ CUI_MOD_PRIMARY, CUI_KEY_COMMA });
    CHECK(app_keybinding_conflict(&loaded2, kb_set) == APP_CONFLICT_SETTINGS);
    int kb_close = app_settings_register_keybinding(&loaded2, "close_tab", "Close Tab",
                                                    (cui_key_combo){ CUI_MOD_PRIMARY, CUI_KEY_W });
    CHECK(app_keybinding_conflict(&loaded2, kb_close) == APP_CONFLICT_NONE);

    (void)remove(path);

    if (g_failures > 0) {
        fprintf(stderr, "settings_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("settings_tests: all passed\n");
    return 0;
}
