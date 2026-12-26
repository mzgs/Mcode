#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "settings.h"
#include "platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <process.h>
#define getpid _getpid
#define rmdir _rmdir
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
    s.mcode.keep_awake_while_running = true;
    s.mcode.project_collapse_caret_only = true;
    s.mcode.always_show_change_counts = true;
    s.mcode.sidebar_max_threads = 7;
    s.mcode.status_bar_providers[APP_AGENT_CLAUDE] = true;
    s.mcode.status_bar_providers[APP_AGENT_CODEX] = false;
    s.mcode.status_bar_providers[APP_AGENT_AGY] = true;
    snprintf(s.mcode.claude_bin, sizeof s.mcode.claude_bin, "/usr/local/bin/claude");
    snprintf(s.mcode.default_claude_model, sizeof s.mcode.default_claude_model, "claude-opus-4-6");
    snprintf(s.mcode.default_codex_model, sizeof s.mcode.default_codex_model, "gpt-5.4");
    snprintf(s.mcode.default_agy_model, sizeof s.mcode.default_agy_model, "gemini-4-neon-xhigh");
    snprintf(s.mcode.default_claude_effort, sizeof s.mcode.default_claude_effort, "max");
    snprintf(s.mcode.default_codex_effort, sizeof s.mcode.default_codex_effort, "xhigh");
    s.mcode.text_gen_agent = APP_TEXT_GEN_CLAUDE;
    snprintf(s.mcode.text_gen_model, sizeof s.mcode.text_gen_model, "haiku");
    snprintf(s.mcode.text_gen_effort, sizeof s.mcode.text_gen_effort, "medium");
    snprintf(s.mcode.custom_instructions, sizeof s.mcode.custom_instructions, "Be concise.");
    snprintf(s.mcode.env_vars, sizeof s.mcode.env_vars, "DEBUG=1\nFOO=bar");
    snprintf(s.mcode.mcp_config_path, sizeof s.mcode.mcp_config_path, "/etc/mcp.json");
    snprintf(s.mcode.android_sdk_path, sizeof s.mcode.android_sdk_path, "/opt/android/sdk");
    snprintf(s.mcode.github_token, sizeof s.mcode.github_token, "ghp_test_token_roundtrip_123");
    s.mcode.external_editor = APP_EDITOR_CURSOR;
    snprintf(s.mcode.external_editor_cmd, sizeof s.mcode.external_editor_cmd, "subl --wait {path}:{line}");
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
    CHECK(loaded.mcode.default_permission_mode == APP_PERM_FULL_ACCESS);
    CHECK(loaded.mcode.auto_approve_permissions);
    CHECK(loaded.mcode.notify_when_unfocused);
    CHECK(!loaded.mcode.notify_sound);
    CHECK(loaded.mcode.keep_awake_while_running);
    CHECK(loaded.mcode.project_collapse_caret_only);
    CHECK(loaded.mcode.always_show_change_counts);
    CHECK(loaded.mcode.sidebar_max_threads == 7);
    CHECK(loaded.mcode.status_bar_providers[APP_AGENT_CLAUDE]);
    CHECK(!loaded.mcode.status_bar_providers[APP_AGENT_CODEX]);
    CHECK(loaded.mcode.status_bar_providers[APP_AGENT_AGY]);
    CHECK_STR(loaded.mcode.claude_bin, "/usr/local/bin/claude");
    CHECK_STR(loaded.mcode.default_claude_model, "claude-opus-4-6");
    CHECK_STR(loaded.mcode.default_codex_model, "gpt-5.4");
    CHECK_STR(loaded.mcode.default_agy_model, "gemini-4-neon-xhigh");
    CHECK_STR(loaded.mcode.default_claude_effort, "max");
    CHECK_STR(loaded.mcode.default_codex_effort, "xhigh");
    CHECK(loaded.mcode.text_gen_agent == APP_TEXT_GEN_CLAUDE);
    CHECK_STR(loaded.mcode.text_gen_model, "haiku");
    CHECK_STR(loaded.mcode.text_gen_effort, "medium");
    CHECK_STR(loaded.mcode.custom_instructions, "Be concise.");
    CHECK_STR(loaded.mcode.env_vars, "DEBUG=1\nFOO=bar");
    CHECK_STR(loaded.mcode.mcp_config_path, "/etc/mcp.json");
    CHECK_STR(loaded.mcode.android_sdk_path, "/opt/android/sdk");
    CHECK_STR(loaded.mcode.github_token, "ghp_test_token_roundtrip_123");
    CHECK(loaded.mcode.external_editor == APP_EDITOR_CURSOR);
    CHECK_STR(loaded.mcode.external_editor_cmd, "subl --wait {path}:{line}");
    CHECK(loaded.appearance.theme_mode == APP_THEME_TOKYO_NIGHT);
    CHECK(loaded.window.width == 1440 && loaded.window.height == 900);

    /* Deferred keybinding should survive an intermediate save before registration */
    CHECK(app_settings_save(&loaded, path));

    app_settings loaded2;
    memset(&loaded2, 0, sizeof loaded2);
    loaded2.defer_unknown_keybindings = true;
    CHECK(app_settings_load(&loaded2, path));
    CHECK_STR(loaded2.mcode.github_token, "ghp_test_token_roundtrip_123");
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

    /* Permission mode round-trip for Plan, Supervised, Auto-accept edits, and Full access */
    static const app_permission_mode k_modes[APP_PERM_COUNT] = {
        APP_PERM_PLAN, APP_PERM_SUPERVISED, APP_PERM_ACCEPT_EDITS, APP_PERM_FULL_ACCESS
    };
    for (int i = 0; i < APP_PERM_COUNT; ++i) {
        loaded2.mcode.default_permission_mode = k_modes[i];
        loaded2.mcode.auto_approve_permissions = (k_modes[i] == APP_PERM_FULL_ACCESS);
        CHECK(app_settings_save(&loaded2, path));
        app_settings check_pm;
        memset(&check_pm, 0, sizeof check_pm);
        CHECK(app_settings_load(&check_pm, path));
        CHECK(check_pm.mcode.default_permission_mode == k_modes[i]);
        CHECK(check_pm.mcode.auto_approve_permissions == (k_modes[i] == APP_PERM_FULL_ACCESS));
    }

    /* Legacy settings.json with only auto_approve_permissions derives default_permission_mode */
    {
        FILE *f = fopen(path, "wb");
        CHECK(f != NULL);
        if (f) {
            fputs("{\"mcode\":{\"auto_approve_permissions\":true}}\n", f);
            fclose(f);
        }
        app_settings legacy;
        memset(&legacy, 0, sizeof legacy);
        legacy.mcode.default_permission_mode = APP_PERM_PLAN;
        CHECK(app_settings_load(&legacy, path));
        CHECK(legacy.mcode.auto_approve_permissions);
        CHECK(legacy.mcode.default_permission_mode == APP_PERM_FULL_ACCESS);
        CHECK(legacy.mcode.text_gen_agent == APP_TEXT_GEN_FOLLOW_THREAD);
        CHECK_STR(legacy.mcode.text_gen_model, "");

        f = fopen(path, "wb");
        CHECK(f != NULL);
        if (f) {
            fputs("{\"mcode\":{\"auto_approve_permissions\":false}}\n", f);
            fclose(f);
        }
        CHECK(app_settings_load(&legacy, path));
        CHECK(!legacy.mcode.auto_approve_permissions);
        CHECK(legacy.mcode.default_permission_mode == APP_PERM_ACCEPT_EDITS);
    }

    /* Text-generation provider & model round-trip for all enum values + alias */
    {
        static const app_text_gen_agent k_tg_modes[APP_TEXT_GEN_COUNT] = {
            APP_TEXT_GEN_FOLLOW_THREAD,
            APP_TEXT_GEN_CLAUDE,
            APP_TEXT_GEN_CODEX,
            APP_TEXT_GEN_AGY,
        };
        for (int i = 0; i < APP_TEXT_GEN_COUNT; ++i) {
            loaded2.mcode.text_gen_agent = k_tg_modes[i];
            if (i == 0) {
                loaded2.mcode.text_gen_model[0] = '\0';
            } else {
                snprintf(loaded2.mcode.text_gen_model, sizeof loaded2.mcode.text_gen_model,
                         "model-%d", i);
            }
            CHECK(app_settings_save(&loaded2, path));
            app_settings check_tg;
            memset(&check_tg, 0, sizeof check_tg);
            CHECK(app_settings_load(&check_tg, path));
            CHECK(check_tg.mcode.text_gen_agent == k_tg_modes[i]);
            if (i == 0) CHECK_STR(check_tg.mcode.text_gen_model, "");
            else {
                char want[32];
                snprintf(want, sizeof want, "model-%d", i);
                CHECK_STR(check_tg.mcode.text_gen_model, want);
            }
        }

        FILE *f = fopen(path, "wb");
        CHECK(f != NULL);
        if (f) {
            fputs("{\"mcode\":{\"text_gen_agent\":\"follow_thread\",\"text_gen_model\":\"\"}}\n", f);
            fclose(f);
        }
        app_settings alias_tg;
        memset(&alias_tg, 0, sizeof alias_tg);
        alias_tg.mcode.text_gen_agent = APP_TEXT_GEN_CODEX;
        CHECK(app_settings_load(&alias_tg, path));
        CHECK(alias_tg.mcode.text_gen_agent == APP_TEXT_GEN_FOLLOW_THREAD);
        CHECK_STR(alias_tg.mcode.text_gen_model, "");
    }

    /* External editor round-trip for all presets + CLI aliases */
    {
        for (int i = 0; i < APP_EDITOR_COUNT; ++i) {
            loaded2.mcode.external_editor = (app_external_editor)i;
            snprintf(loaded2.mcode.external_editor_cmd, sizeof loaded2.mcode.external_editor_cmd,
                     "ed-%d {path}", i);
            CHECK(app_settings_save(&loaded2, path));
            app_settings check_ed;
            memset(&check_ed, 0, sizeof check_ed);
            CHECK(app_settings_load(&check_ed, path));
            CHECK(check_ed.mcode.external_editor == (app_external_editor)i);
            char want[32];
            snprintf(want, sizeof want, "ed-%d {path}", i);
            CHECK_STR(check_ed.mcode.external_editor_cmd, want);
        }

        FILE *f = fopen(path, "wb");
        CHECK(f != NULL);
        if (f) {
            fputs("{\"mcode\":{\"external_editor\":\"code\"}}\n", f);
            fclose(f);
        }
        app_settings alias_ed;
        memset(&alias_ed, 0, sizeof alias_ed);
        CHECK(app_settings_load(&alias_ed, path));
        CHECK(alias_ed.mcode.external_editor == APP_EDITOR_VSCODE);

        f = fopen(path, "wb");
        CHECK(f != NULL);
        if (f) {
            fputs("{\"mcode\":{\"external_editor\":\"nvim\"}}\n", f);
            fclose(f);
        }
        CHECK(app_settings_load(&alias_ed, path));
        CHECK(alias_ed.mcode.external_editor == APP_EDITOR_NEOVIM);
    }

    /* Status bar providers: partial JSON preserves defaults, invalid values ignored, all-false round-trips */
    {
        FILE *f = fopen(path, "wb");
        CHECK(f != NULL);
        if (f) {
            fputs("{\"mcode\":{\"status_bar_providers\":{\"claude\":\"yes\",\"agy\":false}}}\n", f);
            fclose(f);
        }
        app_settings partial_sb;
        memset(&partial_sb, 0, sizeof partial_sb);
        for (int i = 0; i < APP_AGENT_COUNT; ++i) partial_sb.mcode.status_bar_providers[i] = true;
        CHECK(app_settings_load(&partial_sb, path));
        CHECK(partial_sb.mcode.status_bar_providers[APP_AGENT_CLAUDE]);
        CHECK(partial_sb.mcode.status_bar_providers[APP_AGENT_CODEX]);
        CHECK(!partial_sb.mcode.status_bar_providers[APP_AGENT_AGY]);

        for (int i = 0; i < APP_AGENT_COUNT; ++i) partial_sb.mcode.status_bar_providers[i] = false;
        CHECK(app_settings_save(&partial_sb, path));
        app_settings none_sb;
        memset(&none_sb, 0, sizeof none_sb);
        for (int i = 0; i < APP_AGENT_COUNT; ++i) none_sb.mcode.status_bar_providers[i] = true;
        CHECK(app_settings_load(&none_sb, path));
        CHECK(!none_sb.mcode.status_bar_providers[APP_AGENT_CLAUDE]);
        CHECK(!none_sb.mcode.status_bar_providers[APP_AGENT_CODEX]);
        CHECK(!none_sb.mcode.status_bar_providers[APP_AGENT_AGY]);
    }

    /* Sidebar max threads: default fallback, boundary round-trip, and invalid JSON ignored */
    {
        app_settings zeroed;
        memset(&zeroed, 0, sizeof zeroed);
        CHECK(app_settings_sidebar_max_threads(&zeroed) == APP_SIDEBAR_MAX_THREADS_DEFAULT);
        zeroed.mcode.sidebar_max_threads = APP_SIDEBAR_MAX_THREADS_MAX + 1;
        CHECK(app_settings_sidebar_max_threads(&zeroed) == APP_SIDEBAR_MAX_THREADS_DEFAULT);

        static const int k_bounds[2] = { APP_SIDEBAR_MAX_THREADS_MIN, APP_SIDEBAR_MAX_THREADS_MAX };
        for (int i = 0; i < 2; ++i) {
            loaded2.mcode.sidebar_max_threads = k_bounds[i];
            CHECK(app_settings_save(&loaded2, path));
            app_settings check_mt;
            memset(&check_mt, 0, sizeof check_mt);
            CHECK(app_settings_load(&check_mt, path));
            CHECK(check_mt.mcode.sidebar_max_threads == k_bounds[i]);
        }

        static const char *const k_invalid_mt[] = {
            "{\"mcode\":{\"sidebar_max_threads\":0}}\n",
            "{\"mcode\":{\"sidebar_max_threads\":-2}}\n",
            "{\"mcode\":{\"sidebar_max_threads\":51}}\n",
            "{\"mcode\":{\"sidebar_max_threads\":3.5}}\n",
            "{\"mcode\":{\"sidebar_max_threads\":\"5\"}}\n",
        };
        for (size_t i = 0; i < sizeof k_invalid_mt / sizeof k_invalid_mt[0]; ++i) {
            FILE *f = fopen(path, "wb");
            CHECK(f != NULL);
            if (f) {
                fputs(k_invalid_mt[i], f);
                fclose(f);
            }
            app_settings bad_mt;
            memset(&bad_mt, 0, sizeof bad_mt);
            bad_mt.mcode.sidebar_max_threads = 6;
            CHECK(!app_settings_load(&bad_mt, path));
            CHECK(bad_mt.mcode.sidebar_max_threads == 6);
        }
    }

    /* Remote relay settings round-trip */
    {
        loaded2.mcode.remote_enabled = true;
        snprintf(loaded2.mcode.remote_relay_url, sizeof loaded2.mcode.remote_relay_url,
                 "92.6.163.21:7420");
        snprintf(loaded2.mcode.remote_relay_key, sizeof loaded2.mcode.remote_relay_key,
                 "mcr_0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
        snprintf(loaded2.mcode.remote_worker_name, sizeof loaded2.mcode.remote_worker_name,
                 "win-rig");
        CHECK(app_settings_save(&loaded2, path));
        app_settings check_rem;
        memset(&check_rem, 0, sizeof check_rem);
        CHECK(app_settings_load(&check_rem, path));
        CHECK(check_rem.mcode.remote_enabled == true);
        CHECK_STR(check_rem.mcode.remote_relay_url, "92.6.163.21:7420");
        CHECK_STR(check_rem.mcode.remote_relay_key,
                  "mcr_0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
        CHECK_STR(check_rem.mcode.remote_worker_name, "win-rig");
    }

    (void)remove(path);

    /* Default settings/data directory resolves to <userfolder>/.mcode */
    {
        char clean_tmp[512];
        snprintf(clean_tmp, sizeof clean_tmp, "%s", tmp);
        size_t tlen = strlen(clean_tmp);
#ifdef _WIN32
        for (size_t i = 0; i < tlen; ++i)
            if (clean_tmp[i] == '/') clean_tmp[i] = '\\';
        while (tlen > 1 && clean_tmp[tlen - 1] == '\\' && !(tlen == 3 && clean_tmp[1] == ':'))
            clean_tmp[--tlen] = '\0';
        char fake_home[768], fake_home_slash[768], expected_dir[1024], expected_file[1024];
        snprintf(fake_home, sizeof fake_home, "%s\\mcode-home-test-%d", clean_tmp, (int)getpid());
        snprintf(fake_home_slash, sizeof fake_home_slash, "%s\\", fake_home);
        snprintf(expected_dir, sizeof expected_dir, "%s\\.mcode", fake_home);
        snprintf(expected_file, sizeof expected_file, "%s\\settings.json", expected_dir);

        char saved_home[1024] = "";
        DWORD saved_len = GetEnvironmentVariableA("USERPROFILE", saved_home, sizeof saved_home);
        bool had_home = (saved_len > 0 && saved_len < sizeof saved_home);
        CHECK(SetEnvironmentVariableA("USERPROFILE", fake_home_slash) != 0);
#else
        while (tlen > 1 && clean_tmp[tlen - 1] == '/') clean_tmp[--tlen] = '\0';
        char fake_home[768], fake_home_slash[768], expected_dir[1024], expected_file[1024];
        snprintf(fake_home, sizeof fake_home, "%s/mcode-home-test-%d", clean_tmp, (int)getpid());
        snprintf(fake_home_slash, sizeof fake_home_slash, "%s/", fake_home);
        snprintf(expected_dir, sizeof expected_dir, "%s/.mcode", fake_home);
        snprintf(expected_file, sizeof expected_file, "%s/settings.json", expected_dir);

        const char *orig_home = getenv("HOME");
        const char *orig_xdg = getenv("XDG_CONFIG_HOME");
        char saved_home[1024] = "", saved_xdg[1024] = "";
        bool had_home = orig_home != NULL;
        bool had_xdg = orig_xdg != NULL;
        if (had_home) snprintf(saved_home, sizeof saved_home, "%s", orig_home);
        if (had_xdg) snprintf(saved_xdg, sizeof saved_xdg, "%s", orig_xdg);
        CHECK(setenv("HOME", fake_home_slash, 1) == 0);
        CHECK(setenv("XDG_CONFIG_HOME", "/nonexistent/xdg-should-be-ignored", 1) == 0);
#endif
        char dir[1024];
        CHECK(app_settings_dir(dir, sizeof dir, NULL, false));
        CHECK_STR(dir, expected_dir);

        app_settings def_save;
        memset(&def_save, 0, sizeof def_save);
        def_save.mcode.default_agent = APP_AGENT_AGY;
        def_save.appearance.theme_mode = APP_THEME_NORD;
        def_save.appearance.font_scale = 1.0f;
        def_save.window.width = 1200;
        def_save.window.height = 800;
        CHECK(app_settings_save(&def_save, NULL));

        FILE *check_f = fopen(expected_file, "rb");
        CHECK(check_f != NULL);
        if (check_f) fclose(check_f);

        app_settings def_load;
        memset(&def_load, 0, sizeof def_load);
        CHECK(app_settings_load(&def_load, NULL));
        CHECK(def_load.mcode.default_agent == APP_AGENT_AGY);
        CHECK(!def_load.mcode.keep_awake_while_running);
        CHECK(!def_load.mcode.project_collapse_caret_only);
        CHECK(!def_load.mcode.always_show_change_counts);
        CHECK(def_load.mcode.sidebar_max_threads == APP_SIDEBAR_MAX_THREADS_DEFAULT);
        CHECK(def_load.appearance.theme_mode == APP_THEME_NORD);

#ifdef _WIN32
        SetEnvironmentVariableA("USERPROFILE", had_home ? saved_home : NULL);
#else
        if (had_home) setenv("HOME", saved_home, 1); else unsetenv("HOME");
        if (had_xdg) setenv("XDG_CONFIG_HOME", saved_xdg, 1); else unsetenv("XDG_CONFIG_HOME");
#endif
        (void)remove(expected_file);
        (void)rmdir(expected_dir);
        (void)rmdir(fake_home);
    }

    /* Platform keep-awake toggle is idempotent and cleanly released */
    CHECK(!app_platform_is_keep_awake_active());
    app_platform_set_keep_awake(true, "settings_tests keep-awake check");
    CHECK(app_platform_is_keep_awake_active());
    app_platform_set_keep_awake(true, "settings_tests keep-awake check");
    CHECK(app_platform_is_keep_awake_active());
    app_platform_set_keep_awake(false, NULL);
    CHECK(!app_platform_is_keep_awake_active());
    app_platform_set_keep_awake(false, NULL);
    CHECK(!app_platform_is_keep_awake_active());

    if (g_failures > 0) {
        fprintf(stderr, "settings_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("settings_tests: all passed\n");
    return 0;
}
