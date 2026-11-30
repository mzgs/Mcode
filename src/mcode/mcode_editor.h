#ifndef MCODE_EDITOR_H
#define MCODE_EDITOR_H

#include "mcode_types.h"
#include "settings.h"
#include <stdbool.h>
#include <stddef.h>

enum {
    MCODE_EDITOR_MAX_ARGS = 32,
};

typedef struct {
    app_external_editor resolved;
    bool run_in_terminal;
    char label[48];
    char exe[MCODE_PATH_MAX];
    char args[MCODE_EDITOR_MAX_ARGS][MCODE_PATH_MAX + 64];
    int argc;
    char error[256];
} mcode_editor_plan;

/* Human-readable name for an external editor preset. */
const char *mcode_editor_preset_label(app_external_editor editor);

/* Auto-detect the first installed editor (VS Code -> Cursor -> Zed -> Neovim).
 * Returns APP_EDITOR_AUTO if none were found. */
app_external_editor mcode_editor_detect(void);

/* Action label for menus and tooltips (e.g. "Open in VS Code" or "Open in External Editor"). */
void mcode_editor_action_label(const app_settings *settings, app_external_editor detected_auto,
                               char *out, size_t cap);

/* Resolve and build an argv launch plan for opening `target_path` in the configured editor.
 * When `line > 0 && !is_dir`, passes line-jump flags where supported. */
bool mcode_editor_build_plan(const app_settings *settings, app_external_editor detected_auto,
                             const char *target_path, const char *workdir,
                             int line, bool is_dir, mcode_editor_plan *out);

#endif
