#include <cui/cui_app.h>
#include <cui/cui.h>
#include <string.h>
#include "app_chrome.h"
#include "mcode_serve.h"
#include "mcode_ui.h"
#include "platform.h"
#include <stdio.h>

typedef struct {
    app_chrome chrome;
    mcode_app mcode;
} app_state;

static void frame(cui_ctx *ui, void *user) {
    app_state *app = user;
    app_chrome_begin_frame(&app->chrome, ui);
    mcode_app_frame(&app->mcode, ui);
    app_chrome_end_frame(&app->chrome, ui);
}

int main(int argc, char **argv) {
    mcode_serve_opts serve_opts;
    bool serve_help = false;
    char serve_err[256] = "";
    if (mcode_serve_parse_cli(argc, argv, &serve_opts, &serve_help, serve_err, sizeof serve_err)) {
        if (serve_help) {
            fprintf(stderr,
                    "Usage: mcode --serve --relay <host:port> --key <auth-key> [options]\n"
                    "  --relay <host:port>  Mcode Relay server address (or MCODE_RELAY_URL)\n"
                    "  --key <auth-key>     Relay auth key (or MCODE_RELAY_KEY)\n"
                    "  --key-file <path>    Read relay auth key from a file\n"
                    "  --name <label>       Display name for this machine (default: hostname)\n"
                    "  --id <worker-id>     Stable worker ID (default: derived from name)\n"
                    "  --settings <path>    Custom settings.json path\n"
                    "  --db <path>          Custom mcode.db path\n"
                    "  --no-auto-update     Disable automatic daily self-updates\n"
                    "  --quiet              Reduce log output\n");
            return 0;
        }
        if (serve_err[0]) {
            fprintf(stderr, "%s\n", serve_err);
            return 2;
        }
        return mcode_serve_run(&serve_opts);
    }

    static app_state app;
    static app_action_desc actions[] = {
        {
            .id = "new_thread",
            .title = "New Thread",
            .icon = CUI_ICON_PLUS,
            .group = "Threads",
            .menu = APP_MENU_FILE,
            .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_N },
            .on_trigger = mcode_app_action_new_thread,
        },
        {
            .id = "add_project",
            .title = "Add or Create Project...",
            .icon = CUI_ICON_FOLDER_OPEN,
            .group = "Projects",
            .menu = APP_MENU_FILE,
            .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_O },
            .on_trigger = mcode_app_action_add_project,
        },
        {
            .id = "create_project",
            .title = "Create New Project...",
            .icon = CUI_ICON_PLUS,
            .group = "Projects",
            .menu = APP_MENU_FILE,
            .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_N },
            .on_trigger = mcode_app_action_create_project,
        },
        {
            .id = "open_folder",
            .title = "Open Folder in File Manager",
            .icon = CUI_ICON_FOLDER_OPEN,
            .group = "Projects",
            .menu = APP_MENU_FILE,
            .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_F },
            .on_trigger = mcode_app_action_open_folder,
        },
        {
            .id = "open_in_editor",
            .title = "Open in External Editor",
            .icon = CUI_ICON_CODE,
            .group = "Projects",
            .menu = APP_MENU_FILE,
            .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_E },
            .on_trigger = mcode_app_action_open_in_editor,
        },
        {
            .id = "project_actions",
            .title = "Project Quick Actions...",
            .icon = CUI_ICON_SLIDERS_HORIZONTAL,
            .group = "Projects",
            .menu = APP_MENU_FILE,
            .on_trigger = mcode_app_action_project_actions,
        },
        {
            .id = "prompt_snippets",
            .title = "Prompt Snippets...",
            .icon = CUI_ICON_BOOKMARK,
            .group = "Threads",
            .menu = APP_MENU_EDIT,
            .on_trigger = mcode_app_action_prompt_snippets,
        },
        {
            .id = "commit",
            .title = "Commit Changes...",
            .icon = CUI_ICON_CHECK,
            .group = "Git",
            .menu = APP_MENU_EDIT,
            .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_C },
            .on_trigger = mcode_app_action_commit,
        },
        {
            .id = "create_pr",
            .title = "Push & Create Pull Request...",
            .icon = CUI_ICON_ARROW_UP_RIGHT,
            .group = "Git",
            .menu = APP_MENU_EDIT,
            .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_P },
            .on_trigger = mcode_app_action_create_pr,
        },
        {
            .id = "refresh_diff",
            .title = "Refresh Diff",
            .icon = CUI_ICON_REFRESH_CW,
            .group = "Git",
            .menu = APP_MENU_VIEW,
            .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_R },
            .on_trigger = mcode_app_action_refresh_diff,
        },
        {
            .id = "toggle_sidebar",
            .title = "Toggle Sidebar",
            .icon = CUI_ICON_PANEL_LEFT,
            .group = "View",
            .menu = APP_MENU_VIEW,
            .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_B },
            .checked = true,
            .on_trigger = mcode_app_action_toggle_sidebar,
        },
        {
            .id = "toggle_diff",
            .title = "Toggle Changes & Files",
            .icon = CUI_ICON_LAYERS,
            .group = "View",
            .menu = APP_MENU_VIEW,
            .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_D },
            .checked = true,
            .on_trigger = mcode_app_action_toggle_diff,
        },
        {
            .id = "toggle_android",
            .title = "Android Emulator Preview",
            .icon = CUI_ICON_PHONE,
            .group = "View",
            .menu = APP_MENU_VIEW,
            .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_M },
            .on_trigger = mcode_app_action_toggle_android,
        },
#ifdef __APPLE__
        {
            .id = "toggle_ios",
            .title = "iOS Simulator Preview",
            .icon = CUI_ICON_PHONE,
            .group = "View",
            .menu = APP_MENU_VIEW,
            .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_I },
            .on_trigger = mcode_app_action_toggle_ios,
        },
#endif
        {
            .id = "toggle_terminal",
            .title = "Toggle Integrated Terminal",
            .icon = CUI_ICON_SQUARE_TERMINAL,
            .group = "View",
            .menu = APP_MENU_VIEW,
            .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_J },
            .on_trigger = mcode_app_action_toggle_terminal,
        },
        {
            .id = "quick_open",
            .title = "Quick Open File...",
            .icon = CUI_ICON_FILE_TEXT,
            .group = "Navigation",
            .menu = APP_MENU_FILE,
            .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_P },
            .on_trigger = mcode_app_action_quick_open,
        },
        {
            .id = "project_search",
            .title = "Search in Project...",
            .icon = CUI_ICON_SEARCH,
            .group = "Navigation",
            .menu = APP_MENU_EDIT,
            .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_G },
            .on_trigger = mcode_app_action_project_search,
        },
        {
            .id = "find_in_chat",
            .title = "Find in Chat...",
            .icon = CUI_ICON_SEARCH,
            .group = "Navigation",
            .menu = APP_MENU_EDIT,
            .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_F },
            .on_trigger = mcode_app_action_find_in_chat,
        },
        {
            .id = "git_tools",
            .title = "Git Branches, Stash & History...",
            .icon = CUI_ICON_GIT_BRANCH,
            .group = "Git",
            .menu = APP_MENU_EDIT,
            .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_B },
            .on_trigger = mcode_app_action_git_tools,
        },
        {
            .id = "fork_thread",
            .title = "Fork Current Thread",
            .icon = CUI_ICON_COPY,
            .group = "Threads",
            .menu = APP_MENU_FILE,
            .on_trigger = mcode_app_action_fork_thread,
        },
        {
            .id = "export_markdown",
            .title = "Export Thread as Markdown...",
            .icon = CUI_ICON_DOWNLOAD,
            .group = "Threads",
            .menu = APP_MENU_FILE,
            .on_trigger = mcode_app_action_export_markdown,
        },
        {
            .id = "next_attention",
            .title = "Jump to Next Waiting Agent",
            .icon = CUI_ICON_SHIELD,
            .group = "Threads",
            .menu = APP_MENU_VIEW,
            .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_J },
            .disabled = true,
            .on_trigger = mcode_app_action_next_attention,
        },
        {
            .id = "close_tab",
            .title = "Close Tab",
            .icon = CUI_ICON_X,
            .group = "Navigation",
            .menu = APP_MENU_FILE,
            .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_W },
            .disabled = true,
            .on_trigger = mcode_app_action_close_tab,
        },
    };

    int exit_code = 0;
    if (!app_chrome_init(&app.chrome, argc, argv, &exit_code))
        return exit_code;

    for (size_t i = 0; i < sizeof actions / sizeof actions[0]; ++i) {
        if (strcmp(actions[i].id, "open_folder") == 0) {
            actions[i].title = app_open_folder_label();
            break;
        }
    }
    mcode_app_init(&app.mcode, &app.chrome);
    app_chrome_register_actions(&app.chrome, actions,
                                sizeof actions / sizeof actions[0], &app.mcode);
    app_chrome_set_palette_provider(&app.chrome, mcode_app_palette_provider, &app.mcode);

    cui_app_desc desc = app_chrome_app_desc(&app.chrome);
    int status = cui_app_run(&desc, frame, &app);
    mcode_app_shutdown(&app.mcode);
    app_chrome_shutdown(&app.chrome);
    return status;
}
