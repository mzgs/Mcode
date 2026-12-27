/* Theme-adapted tooltip renderer.
 * shortcut: pinned CUI hardcodes inverted white/black colors in cui__tooltip_render;
 * replace with a CUI tooltip theme token if CUI adds one. */
#include "chrome_internal.h"
#include "cui_internal.h"

/* Mirrors cui__tooltip_state in CUI's cui_overlay.c (state id 0x7001717u). */
typedef struct {
    char text[256];
    cui_id anchor, shown;
    cui_transition t;
    double last_shown;
    bool visible, passive;
} cui_overlay_tooltip_state;

typedef struct {
    char text[256];
    cui_id anchor, shown;
    cui_transition t;
} chrome_tooltip_state;

void app_chrome_suppress_last_text_tooltip(cui_ctx *ui) {
    if (!ui || ui->node_count <= 0) return;
    cui_node *n = &ui->nodes[ui->node_count - 1];
    /* Clearing the synthetic nowrap text ID prevents CUI's passive truncation tooltip. */
    if ((n->flags & CUI_NF_TEXT) && !(n->flags & CUI_NF_INTERACTIVE)) n->id = 0;
}

void chrome_render_tooltip(cui_ctx *ui) {
    if (!ui) return;
    cui_overlay_tooltip_state *tt =
        cui_state(ui, 0x7001717u, sizeof(cui_overlay_tooltip_state));
    chrome_tooltip_state *st =
        cui_state(ui, 0x4D435454u, sizeof(chrome_tooltip_state));

    bool show = tt->visible && tt->text[0] != '\0' &&
                (tt->passive || ui->hot == tt->anchor);
    if (show) {
        memcpy(st->text, tt->text, sizeof st->text);
        st->text[sizeof st->text - 1] = '\0';
        st->anchor = tt->anchor;
        /* Keep CUI's warm-hover timestamp fresh so adjacent tooltips appear without delay. */
        tt->last_shown = ui->time;
    }
    /* Suppress CUI's built-in unthemed tooltip pass in cui_end_frame(). */
    tt->visible = false;
    tt->passive = false;
    tt->t = (cui_transition){ 0 };
    tt->shown = 0;

    bool neighbour = show && st->shown && st->anchor != st->shown;
    cui__transition(ui, &st->t, show ? 1.0f : 0.0f,
                    neighbour ? 0.0f : CUI__T_TOOLTIP, CUI__EASE_ENTER);
    if (st->t.x == 0.0f || !st->anchor || st->text[0] == '\0') {
        st->shown = 0;
        return;
    }
    st->shown = st->anchor;

    float t = cui__clampf(st->t.x, 0.0f, 1.0f);
    bool dark = (ui->mode == CUI_THEME_DARK);
    cui_color bg = CUI_C(ui, SURFACE_RAISED);
    cui_color border = cui_mix(CUI_C(ui, BORDER), CUI_C(ui, BORDER_STRONG),
                               dark ? 0.55f : 0.25f);
    cui_color fg = CUI_C(ui, FOREGROUND);
    cui_color key_bg = cui_alpha(fg, dark ? 0.08f : 0.06f);
    cui_color key_bdr = cui_alpha(fg, dark ? 0.14f : 0.12f);
    cui_color key_fg = CUI_C(ui, TEXT_SECONDARY);

    int root = cui__float_begin(ui, 0x7001718u, 0x7FFFFFF0, st->anchor, CUI_PLACE_TOP, 6);
    cui_node *n = &ui->nodes[root];
    n->bg = bg;
    n->border = 1.0f;
    n->border_color = border;
    n->radius = CUI_CORNERS(6.0f);
    n->pad[0] = n->pad[2] = 5;
    n->pad[1] = n->pad[3] = 9;
    n->opacity = t;
    n->scale = CUI__ENTER_SCALE + (1.0f - CUI__ENTER_SCALE) * t;
    n->ty = (1.0f - t) * 3.0f;
    n->max_w = 280;
    n->elevation = CUI_ELEVATION_FLOATING;
    n->elevation_alpha = 0.75f;

    /* "Label  ·  Ctrl B": render shortcut keys as theme-matched keycaps. */
    const char *sep = strstr(st->text, "  \xc2\xb7  ");
    if (sep) {
        n->dir = CUI_ROW;
        n->align = CUI_ALIGN_CENTER;
        n->gap = 8;
        n->pad[1] = 5;
        n->pad[3] = 8;
        int tx = cui__text_node(ui, st->text, (int)(sep - st->text),
                                CUI_FONT_MEDIUM, cui__fs(ui, ui->theme.text_sm),
                                fg, false);
        ui->nodes[tx].line_height = 1.35f;
        const char *keys = sep + 6;
        int row = cui__node_new(ui, 0);
        ui->nodes[row].dir = CUI_ROW;
        ui->nodes[row].gap = 3;
        cui__open(ui, row);
        while (*keys) {
            const char *e = strchr(keys, ' ');
            int len = e ? (int)(e - keys) : (int)strlen(keys);
            if (len > 0) {
                int k = cui__node_new(ui, 0);
                cui_node *kn = &ui->nodes[k];
                kn->pad[1] = kn->pad[3] = 5;
                kn->pad[0] = kn->pad[2] = 1;
                kn->radius = CUI_CORNERS(4.0f);
                kn->bg = key_bg;
                kn->border = 1.0f;
                kn->border_color = key_bdr;
                kn->min_w = 18;
                kn->dir = CUI_ROW;
                kn->justify = CUI_JUSTIFY_CENTER;
                cui__open(ui, k);
                int kt = cui__text_node(ui, keys, len, CUI_FONT_MEDIUM,
                                        cui__fs(ui, ui->theme.text_xs),
                                        key_fg, false);
                ui->nodes[kt].line_height = 1.4f;
                cui__close(ui);
            }
            if (!e) break;
            keys = e + 1;
        }
        cui__close(ui);
    } else {
        int tx = cui__text_node(ui, st->text, -1, CUI_FONT_MEDIUM,
                                cui__fs(ui, ui->theme.text_sm), fg, true);
        ui->nodes[tx].line_height = 1.35f;
    }
    cui__float_end(ui);
}

cui_markdown_result app_chrome_markdown_ex(cui_ctx *ui, const char *id,
                                           const char *text,
                                           const cui_markdown_opts *opts,
                                           cui_color link_color) {
    cui_markdown_result empty = { .task_offset = -1 };
    if (!ui) return empty;
    /* shortcut: pinned CUI forces neutral-accent markdown links to FOREGROUND;
     * replace with a CUI markdown link_color option if CUI adds one. */
    cui_accent prev_accent = ui->accent;
    cui_color prev_strong = ui->theme.colors[CUI_TOKEN_ACCENT_STRONG];
    bool override_link = cui__color_set(link_color) &&
                         (!opts || !cui__color_set(opts->color));
    if (override_link) {
        ui->accent = CUI_ACCENT_BLUE;
        ui->theme.colors[CUI_TOKEN_ACCENT_STRONG] = cui_color_of(ui, link_color);
    }
    cui_markdown_result res = cui_markdown_ex(ui, id, text, opts);
    if (override_link) {
        ui->accent = prev_accent;
        ui->theme.colors[CUI_TOKEN_ACCENT_STRONG] = prev_strong;
    }
    return res;
}
