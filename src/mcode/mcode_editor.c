#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_editor.h"
#include "mcode_proc.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

const char *mcode_editor_preset_label(app_external_editor editor) {
    switch (editor) {
    case APP_EDITOR_VSCODE: return "VS Code";
    case APP_EDITOR_CURSOR: return "Cursor";
    case APP_EDITOR_ZED:    return "Zed";
    case APP_EDITOR_NEOVIM: return "Neovim";
    case APP_EDITOR_CUSTOM: return "Custom";
    case APP_EDITOR_AUTO:
    default:                return "Auto";
    }
}

static bool path_is_exec_file(const char *path) {
    if (!path || !path[0]) return false;
#ifdef _WIN32
    DWORD attrs = GetFileAttributesA(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && !S_ISDIR(st.st_mode) && access(path, X_OK) == 0;
#endif
}

#ifdef __APPLE__
static bool path_is_dir(const char *path) {
    if (!path || !path[0]) return false;
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool find_macos_app(const char *app_name, const char *cli_rel,
                           char *exe_out, size_t exe_cap,
                           char *app_out, size_t app_cap) {
    const char *home = getenv("HOME");
    char dirs[2][MCODE_PATH_MAX];
    int ndirs = 1;
    snprintf(dirs[0], sizeof dirs[0], "/Applications");
    if (home && home[0]) {
        snprintf(dirs[1], sizeof dirs[1], "%s/Applications", home);
        ndirs = 2;
    }

    for (int i = 0; i < ndirs; ++i) {
        if (cli_rel && cli_rel[0]) {
            char cli[MCODE_PATH_MAX];
            int n = snprintf(cli, sizeof cli, "%s/%s/%s", dirs[i], app_name, cli_rel);
            if (n > 0 && (size_t)n < sizeof cli && path_is_exec_file(cli)) {
                if (exe_out && exe_cap > 0) snprintf(exe_out, exe_cap, "%s", cli);
                return true;
            }
        }
        char app_path[MCODE_PATH_MAX];
        int n = snprintf(app_path, sizeof app_path, "%s/%s", dirs[i], app_name);
        if (n > 0 && (size_t)n < sizeof app_path && path_is_dir(app_path)) {
            if (app_out && app_cap > 0) snprintf(app_out, app_cap, "%s", app_path);
            return true;
        }
    }
    return false;
}
#endif

static bool resolve_preset_editor(app_external_editor editor,
                                  char *exe_out, size_t exe_cap,
                                  char *macos_app_out, size_t app_cap) {
    if (exe_out && exe_cap > 0) exe_out[0] = '\0';
    if (macos_app_out && app_cap > 0) macos_app_out[0] = '\0';

    if (editor == APP_EDITOR_VSCODE) {
        if (mcode_find_executable("code", exe_out, exe_cap)) return true;
#ifdef __APPLE__
        return find_macos_app("Visual Studio Code.app", "Contents/Resources/app/bin/code",
                              exe_out, exe_cap, macos_app_out, app_cap);
#elif defined(_WIN32)
        const char *local = getenv("LOCALAPPDATA");
        const char *pf = getenv("ProgramFiles");
        char cand[MCODE_PATH_MAX];
        if (local && local[0]) {
            snprintf(cand, sizeof cand, "%s\\Programs\\Microsoft VS Code\\bin\\code.cmd", local);
            if (path_is_exec_file(cand)) { snprintf(exe_out, exe_cap, "%s", cand); return true; }
        }
        if (pf && pf[0]) {
            snprintf(cand, sizeof cand, "%s\\Microsoft VS Code\\bin\\code.cmd", pf);
            if (path_is_exec_file(cand)) { snprintf(exe_out, exe_cap, "%s", cand); return true; }
        }
#endif
        return false;
    }

    if (editor == APP_EDITOR_CURSOR) {
        if (mcode_find_executable("cursor", exe_out, exe_cap)) return true;
#ifdef __APPLE__
        return find_macos_app("Cursor.app", "Contents/Resources/app/bin/cursor",
                              exe_out, exe_cap, macos_app_out, app_cap);
#elif defined(_WIN32)
        const char *local = getenv("LOCALAPPDATA");
        char cand[MCODE_PATH_MAX];
        if (local && local[0]) {
            snprintf(cand, sizeof cand, "%s\\Programs\\cursor\\resources\\app\\bin\\cursor.cmd", local);
            if (path_is_exec_file(cand)) { snprintf(exe_out, exe_cap, "%s", cand); return true; }
            snprintf(cand, sizeof cand, "%s\\Programs\\Cursor\\resources\\app\\bin\\cursor.cmd", local);
            if (path_is_exec_file(cand)) { snprintf(exe_out, exe_cap, "%s", cand); return true; }
        }
#endif
        return false;
    }

    if (editor == APP_EDITOR_ZED) {
        if (mcode_find_executable("zed", exe_out, exe_cap)) return true;
#if !defined(__APPLE__) && !defined(_WIN32)
        if (mcode_find_executable("zeditor", exe_out, exe_cap)) return true;
#endif
#ifdef __APPLE__
        return find_macos_app("Zed.app", "Contents/MacOS/cli",
                              exe_out, exe_cap, macos_app_out, app_cap);
#endif
        return false;
    }

    if (editor == APP_EDITOR_NEOVIM) {
        return mcode_find_executable("nvim", exe_out, exe_cap);
    }

    return false;
}

app_external_editor mcode_editor_detect(void) {
    static const app_external_editor order[] = {
        APP_EDITOR_VSCODE, APP_EDITOR_CURSOR, APP_EDITOR_ZED, APP_EDITOR_NEOVIM
    };
    char exe[MCODE_PATH_MAX], app_bundle[MCODE_PATH_MAX];
    for (size_t i = 0; i < sizeof order / sizeof order[0]; ++i) {
        if (resolve_preset_editor(order[i], exe, sizeof exe, app_bundle, sizeof app_bundle)) {
            return order[i];
        }
    }
    return APP_EDITOR_AUTO;
}

void mcode_editor_action_label(const app_settings *settings, app_external_editor detected_auto,
                               char *out, size_t cap) {
    if (!out || cap == 0) return;
    app_external_editor ed = settings ? settings->mcode.external_editor : APP_EDITOR_AUTO;
    if (ed == APP_EDITOR_AUTO) ed = detected_auto;
    if (ed == APP_EDITOR_VSCODE || ed == APP_EDITOR_CURSOR ||
        ed == APP_EDITOR_ZED || ed == APP_EDITOR_NEOVIM) {
        snprintf(out, cap, "Open in %s", mcode_editor_preset_label(ed));
    } else {
        snprintf(out, cap, "Open in External Editor");
    }
}

static bool plan_push_arg(mcode_editor_plan *plan, const char *arg) {
    if (!plan || !arg || plan->argc >= MCODE_EDITOR_MAX_ARGS) return false;
    size_t len = strlen(arg);
    if (len >= sizeof plan->args[0]) return false;
    memcpy(plan->args[plan->argc], arg, len + 1);
    plan->argc++;
    return true;
}

static void expand_placeholders(const char *src, const char *target_path,
                                const char *workdir, int line,
                                char *dst, size_t dst_cap, bool *had_path_out) {
    char line_buf[32];
    snprintf(line_buf, sizeof line_buf, "%d", line > 0 ? line : 1);
    const char *eff_wd = (workdir && workdir[0]) ? workdir : "";
    size_t w = 0;
    for (const char *p = src; *p && w + 1 < dst_cap; ) {
        const char *rep = NULL;
        size_t skip = 0;
        if (strncmp(p, "{path}", 6) == 0) {
            rep = target_path;
            skip = 6;
            if (had_path_out) *had_path_out = true;
        } else if (strncmp(p, "{line}", 6) == 0) {
            rep = line_buf;
            skip = 6;
        } else if (strncmp(p, "{workdir}", 9) == 0) {
            rep = eff_wd;
            skip = 9;
        }
        if (rep) {
            size_t rlen = strlen(rep);
            if (rlen > dst_cap - 1 - w) rlen = dst_cap - 1 - w;
            memcpy(dst + w, rep, rlen);
            w += rlen;
            p += skip;
        } else {
            dst[w++] = *p++;
        }
    }
    dst[w] = '\0';
}

/* Split a custom editor command line into argv tokens without invoking a shell. */
static bool parse_custom_command(const char *cmd, const char *target_path,
                                 const char *workdir, int line,
                                 mcode_editor_plan *out) {
    if (!cmd) return false;
    const char *p = cmd;
    bool had_path = false;

    while (*p) {
        while (*p && isspace((unsigned char)*p)) ++p;
        if (!*p) break;

        char raw[MCODE_PATH_MAX + 64];
        size_t rlen = 0;
        char quote = 0;
        while (*p) {
            char c = *p;
            if (quote) {
                if (c == quote) {
                    quote = 0;
                    ++p;
                    continue;
                }
                if (c == '\\' && quote == '"' && (p[1] == '"' || p[1] == '\\')) {
                    ++p;
                    c = *p;
                }
            } else {
                if (isspace((unsigned char)*p)) break;
                if (c == '\'' || c == '"') {
                    quote = c;
                    ++p;
                    continue;
                }
#ifndef _WIN32
                if (c == '\\' && p[1]) {
                    ++p;
                    c = *p;
                }
#endif
            }
            if (rlen + 1 < sizeof raw) raw[rlen++] = c;
            ++p;
        }
        if (quote != 0) {
            snprintf(out->error, sizeof out->error, "Unclosed quote in custom editor command.");
            return false;
        }
        raw[rlen] = '\0';

        char expanded[MCODE_PATH_MAX + 64];
        expand_placeholders(raw, target_path, workdir, line,
                            expanded, sizeof expanded, &had_path);
        if (!plan_push_arg(out, expanded)) {
            snprintf(out->error, sizeof out->error, "Custom editor command has too many arguments.");
            return false;
        }
    }

    if (out->argc == 0) {
        snprintf(out->error, sizeof out->error,
                 "Configure a custom editor command in Settings \xe2\x86\x92 General.");
        return false;
    }

    if (!had_path) {
        if (!plan_push_arg(out, target_path)) {
            snprintf(out->error, sizeof out->error, "Custom editor command has too many arguments.");
            return false;
        }
    }

#ifdef __APPLE__
    size_t elen = strlen(out->args[0]);
    if (elen > 4 &&
        tolower((unsigned char)out->args[0][elen - 4]) == '.' &&
        tolower((unsigned char)out->args[0][elen - 3]) == 'a' &&
        tolower((unsigned char)out->args[0][elen - 2]) == 'p' &&
        tolower((unsigned char)out->args[0][elen - 1]) == 'p' &&
        path_is_dir(out->args[0])) {
        if (out->argc + 2 > MCODE_EDITOR_MAX_ARGS) {
            snprintf(out->error, sizeof out->error, "Custom editor command has too many arguments.");
            return false;
        }
        for (int i = out->argc - 1; i >= 0; --i) {
            memcpy(out->args[i + 2], out->args[i], sizeof out->args[0]);
        }
        snprintf(out->args[0], sizeof out->args[0], "/usr/bin/open");
        snprintf(out->args[1], sizeof out->args[1], "-a");
        out->argc += 2;
    }
#endif

    snprintf(out->exe, sizeof out->exe, "%s", out->args[0]);
    snprintf(out->label, sizeof out->label, "External Editor");
    out->resolved = APP_EDITOR_CUSTOM;
    return true;
}

bool mcode_editor_build_plan(const app_settings *settings, app_external_editor detected_auto,
                             const char *target_path, const char *workdir,
                             int line, bool is_dir, mcode_editor_plan *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!target_path || !target_path[0]) {
        snprintf(out->error, sizeof out->error, "No target file or folder selected.");
        return false;
    }

    app_external_editor ed = settings ? settings->mcode.external_editor : APP_EDITOR_AUTO;
    if (ed == APP_EDITOR_CUSTOM) {
        const char *cmd = settings ? settings->mcode.external_editor_cmd : "";
        return parse_custom_command(cmd, target_path, workdir, line, out);
    }

    char exe[MCODE_PATH_MAX] = "";
    char macos_app[MCODE_PATH_MAX] = "";
    if (ed == APP_EDITOR_AUTO) {
        app_external_editor cand = detected_auto;
        if (cand >= APP_EDITOR_VSCODE && cand <= APP_EDITOR_NEOVIM &&
            resolve_preset_editor(cand, exe, sizeof exe, macos_app, sizeof macos_app)) {
            ed = cand;
        } else {
            ed = mcode_editor_detect();
            if (ed == APP_EDITOR_AUTO ||
                !resolve_preset_editor(ed, exe, sizeof exe, macos_app, sizeof macos_app)) {
                snprintf(out->error, sizeof out->error,
                         "No editor found (VS Code, Cursor, Zed, or Neovim). Configure one in Settings \xe2\x86\x92 General.");
                return false;
            }
        }
    } else if (!resolve_preset_editor(ed, exe, sizeof exe, macos_app, sizeof macos_app)) {
        const char *cli_hint = (ed == APP_EDITOR_VSCODE) ? "code"
                             : (ed == APP_EDITOR_CURSOR) ? "cursor"
                             : (ed == APP_EDITOR_ZED)    ? "zed"
                             : "nvim";
        snprintf(out->error, sizeof out->error,
                 "%s ('%s') was not found. Install it or choose another editor in Settings \xe2\x86\x92 General.",
                 mcode_editor_preset_label(ed), cli_hint);
        return false;
    }

    out->resolved = ed;
    snprintf(out->label, sizeof out->label, "%s", mcode_editor_preset_label(ed));

    if (ed == APP_EDITOR_NEOVIM) {
        out->run_in_terminal = true;
        snprintf(out->exe, sizeof out->exe, "%s", exe);
        plan_push_arg(out, exe);
        if (!is_dir && line > 0) {
            char plus_line[32];
            snprintf(plus_line, sizeof plus_line, "+%d", line);
            plan_push_arg(out, plus_line);
        }
        plan_push_arg(out, target_path);
        return true;
    }

    if (exe[0]) {
        snprintf(out->exe, sizeof out->exe, "%s", exe);
        plan_push_arg(out, exe);
        if ((ed == APP_EDITOR_VSCODE || ed == APP_EDITOR_CURSOR) && !is_dir && line > 0) {
            char loc[MCODE_PATH_MAX + 32];
            snprintf(loc, sizeof loc, "%s:%d", target_path, line);
            plan_push_arg(out, "--goto");
            plan_push_arg(out, loc);
        } else if (ed == APP_EDITOR_ZED && !is_dir && line > 0) {
            char loc[MCODE_PATH_MAX + 32];
            snprintf(loc, sizeof loc, "%s:%d", target_path, line);
            plan_push_arg(out, loc);
        } else {
            plan_push_arg(out, target_path);
        }
        return true;
    }

    if (macos_app[0]) {
        snprintf(out->exe, sizeof out->exe, "/usr/bin/open");
        plan_push_arg(out, "/usr/bin/open");
        plan_push_arg(out, "-a");
        plan_push_arg(out, macos_app);
        plan_push_arg(out, target_path);
        return true;
    }

    snprintf(out->error, sizeof out->error, "Could not resolve editor executable.");
    return false;
}
