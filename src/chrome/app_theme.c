#include "app_theme.h"

/* Aggregate brace initializers (not compound literals) so MSVC accepts them in static const tables. */
#define RGB(hex)  { (uint8_t)(((uint32_t)(hex) >> 16) & 0xffu), (uint8_t)(((uint32_t)(hex) >> 8) & 0xffu), (uint8_t)((uint32_t)(hex) & 0xffu), 255u }
#define RGBA(hex) { (uint8_t)(((uint32_t)(hex) >> 24) & 0xffu), (uint8_t)(((uint32_t)(hex) >> 16) & 0xffu), (uint8_t)(((uint32_t)(hex) >> 8) & 0xffu), (uint8_t)((uint32_t)(hex) & 0xffu) }

static const app_theme_spec k_theme_specs[APP_THEME_COUNT] = {
    [APP_THEME_SYSTEM] = {
        .mode = APP_THEME_SYSTEM,
        .id = "system",
        .label = "System",
        .palette_title = "Theme: System",
        .icon = CUI_ICON_MONITOR,
        .is_dark = false,
        .has_accent = false,
    },

    [APP_THEME_LIGHT] = {
        .mode = APP_THEME_LIGHT,
        .id = "light",
        .label = "Light",
        .palette_title = "Theme: Light",
        .icon = CUI_ICON_SUN,
        .is_dark = false,
        .has_accent = false,
        .chrome_bg = RGB(0xf5f6f8),
        .chrome_input_bg = RGB(0xffffff),
        .background = RGB(0xffffff),
        .surface = RGB(0xffffff),
        .surface_raised = RGB(0xffffff),
        .surface_muted = RGB(0xf5f6f8),
        .foreground = RGB(0x1d1f24),
        .text_secondary = RGB(0x5e6472),
        .text_muted = RGB(0x7c8291),
        .border = RGB(0xe3e6ec),
        .border_subtle = RGB(0xedf0f4),
        .border_strong = RGB(0xb7bcc8),
        .accent = RGB(0x3a3e47),
        .accent_strong = RGB(0x23262d),
        .accent_subtle = RGBA(0x3a3e471au),
        .accent_foreground = RGB(0xffffff),
        .focus_ring = RGBA(0x4b83e8e6u),
        .control_on = RGB(0x262930),
        .control_glyph = RGB(0xffffff),
        .control_track = RGB(0xdcdfe6),
        .control_track_hover = RGB(0xcfd3dc),
        .control_thumb = RGB(0xffffff),
        .control_thumb_on = RGB(0xffffff),
        .success = RGB(0x168053),
        .warning = RGB(0xa86408),
        .danger = RGB(0xcf302b),
        .info = RGB(0x256cc2),
        .tone_sky = RGB(0x256cc2),
        .tone_teal = RGB(0x0f7c7a),
        .tone_green = RGB(0x168053),
        .tone_amber = RGB(0xa86408),
        .tone_rose = RGB(0xc43154),
        .tone_orchid = RGB(0xa63487),
        .tone_violet = RGB(0x6c47c2),
        .scrim = RGBA(0x0a0a0c52u),
        .series = {
            RGB(0x2a78d6), RGB(0xeb6834), RGB(0x1baf7a),
            RGB(0x6250d6), RGB(0xeda100), RGB(0xe87ba4),
        },
        .term_bg = RGB(0xffffff),
        .term_fg = RGB(0x18181b),
        .term_cursor = RGB(0x18181b),
        .term_selection = RGBA(0x2563eb38u),
        .term_ansi = {
            0x27272a, 0xc4302b, 0x2e7d32, 0x9a6700, 0x1f5fbf, 0x8e3fb0, 0x0f7c84, 0x71717a,
            0x52525b, 0xe5484d, 0x30a46c, 0xb08300, 0x3e7bfa, 0xab4aba, 0x12a4ad, 0x18181b,
        },
    },

    [APP_THEME_DARK] = {
        .mode = APP_THEME_DARK,
        .id = "dark",
        .label = "Dark Default",
        .palette_title = "Theme: Dark Default",
        .icon = CUI_ICON_MOON,
        .is_dark = true,
        .has_accent = false,
        /* Deep cool-graphite surface ladder: avoids pure #000000 halation while
         * keeping chrome rails (#0f1014), workspace (#141519), and cards distinct. */
        .chrome_bg = RGB(0x0f1014),
        .chrome_input_bg = RGB(0x16181e),
        .background = RGB(0x141519),
        .surface = RGB(0x1a1c22),
        .surface_raised = RGB(0x20222a),
        .surface_muted = RGB(0x252831),
        .foreground = RGB(0xf0f1f5),
        .text_secondary = RGB(0xb2b6c2),
        .text_muted = RGB(0x828796),
        .border = RGB(0x292c36),
        .border_subtle = RGB(0x20222b),
        .border_strong = RGB(0x484c5c),
        .accent = RGB(0xc8ccd6),
        .accent_strong = RGB(0xe4e6ec),
        .accent_subtle = RGBA(0xc8ccd621u),
        .accent_foreground = RGB(0x141519),
        .focus_ring = RGBA(0x6b9ff2e6u),
        .control_on = RGB(0xe8eaf0),
        .control_glyph = RGB(0x16181e),
        .control_track = RGB(0x363a47),
        .control_track_hover = RGB(0x434857),
        .control_thumb = RGB(0xf4f5f8),
        .control_thumb_on = RGB(0x16181e),
        .success = RGB(0x52d198),
        .warning = RGB(0xeec064),
        .danger = RGB(0xef6c6c),
        .info = RGB(0x74b4f0),
        .tone_sky = RGB(0x74b4f0),
        .tone_teal = RGB(0x56d1c6),
        .tone_green = RGB(0x52d198),
        .tone_amber = RGB(0xeec064),
        .tone_rose = RGB(0xef7282),
        .tone_orchid = RGB(0xe285c8),
        .tone_violet = RGB(0xa992f0),
        .scrim = RGBA(0x0000008cu),
        .series = {
            RGB(0x4892ed), RGB(0xe8672e), RGB(0x20ab7a),
            RGB(0x8e7fe6), RGB(0xd17f00), RGB(0xdd6197),
        },
        .term_bg = RGB(0x111217),
        .term_fg = RGB(0xe4e4e7),
        .term_cursor = RGB(0xe4e4e7),
        .term_selection = RGBA(0x60a5fa48u),
        .term_ansi = {
            0x27272a, 0xf87171, 0x4ade80, 0xfacc15, 0x60a5fa, 0xc084fc, 0x22d3ee, 0xe4e4e7,
            0x52525b, 0xfca5a5, 0x86efac, 0xfde047, 0x93c5fd, 0xd8b4fe, 0x67e8f9, 0xfafafa,
        },
    },

    [APP_THEME_TOKYO_NIGHT] = {
        .mode = APP_THEME_TOKYO_NIGHT,
        .id = "tokyo_night",
        .label = "Tokyo Night",
        .palette_title = "Theme: Tokyo Night",
        .icon = CUI_ICON_MOON,
        .is_dark = true,
        .has_accent = true,
        .chrome_bg = RGB(0x16161e),
        .chrome_input_bg = RGB(0x1d202f),
        .background = RGB(0x1a1b26),
        .surface = RGB(0x1f2335),
        .surface_raised = RGB(0x24283b),
        .surface_muted = RGB(0x292e42),
        .foreground = RGB(0xc0caf5),
        .text_secondary = RGB(0xa9b1d6),
        .text_muted = RGB(0x6b7499),
        .border = RGB(0x292e42),
        .border_subtle = RGB(0x222638),
        .border_strong = RGB(0x414868),
        .accent = RGB(0x7aa2f7),
        .accent_strong = RGB(0x95b6ff),
        .accent_subtle = RGBA(0x7aa2f733u),
        .accent_foreground = RGB(0x15161e),
        .focus_ring = RGBA(0x7aa2f7ccu),
        .control_on = RGB(0x7aa2f7),
        .control_glyph = RGB(0x15161e),
        .control_track = RGB(0x333a54),
        .control_track_hover = RGB(0x3f4766),
        .control_thumb = RGB(0xc0caf5),
        .control_thumb_on = RGB(0x15161e),
        .success = RGB(0x9ece6a),
        .warning = RGB(0xe0af68),
        .danger = RGB(0xf7768e),
        .info = RGB(0x7aa2f7),
        .tone_sky = RGB(0x7aa2f7),
        .tone_teal = RGB(0x73daca),
        .tone_green = RGB(0x9ece6a),
        .tone_amber = RGB(0xe0af68),
        .tone_rose = RGB(0xf7768e),
        .tone_orchid = RGB(0xff757f),
        .tone_violet = RGB(0xbb9af7),
        .scrim = RGBA(0x0a0b1296u),
        .series = {
            RGB(0x7aa2f7), RGB(0xff9e64), RGB(0x73daca),
            RGB(0xbb9af7), RGB(0xe0af68), RGB(0xf7768e),
        },
        .term_bg = RGB(0x1a1b26),
        .term_fg = RGB(0xc0caf5),
        .term_cursor = RGB(0xc0caf5),
        .term_selection = RGBA(0x33467caau),
        .term_ansi = {
            0x15161e, 0xf7768e, 0x9ece6a, 0xe0af68, 0x7aa2f7, 0xbb9af7, 0x7dcfff, 0xa9b1d6,
            0x414868, 0xf7768e, 0x9ece6a, 0xe0af68, 0x7aa2f7, 0xbb9af7, 0x7dcfff, 0xc0caf5,
        },
    },

    [APP_THEME_CATPPUCCIN_MOCHA] = {
        .mode = APP_THEME_CATPPUCCIN_MOCHA,
        .id = "catppuccin_mocha",
        .label = "Catppuccin Mocha",
        .palette_title = "Theme: Catppuccin Mocha",
        .icon = CUI_ICON_MOON,
        .is_dark = true,
        .has_accent = true,
        .chrome_bg = RGB(0x181825),
        .chrome_input_bg = RGB(0x232334),
        .background = RGB(0x1e1e2e),
        .surface = RGB(0x262637),
        .surface_raised = RGB(0x313244),
        .surface_muted = RGB(0x37394d),
        .foreground = RGB(0xcdd6f4),
        .text_secondary = RGB(0xbac2de),
        .text_muted = RGB(0x9399b2),
        .border = RGB(0x313244),
        .border_subtle = RGB(0x28293a),
        .border_strong = RGB(0x585b70),
        .accent = RGB(0xcba6f7),
        .accent_strong = RGB(0xd9beff),
        .accent_subtle = RGBA(0xcba6f733u),
        .accent_foreground = RGB(0x181825),
        .focus_ring = RGBA(0xcba6f7ccu),
        .control_on = RGB(0xcba6f7),
        .control_glyph = RGB(0x181825),
        .control_track = RGB(0x45475a),
        .control_track_hover = RGB(0x585b70),
        .control_thumb = RGB(0xcdd6f4),
        .control_thumb_on = RGB(0x181825),
        .success = RGB(0xa6e3a1),
        .warning = RGB(0xf9e2af),
        .danger = RGB(0xf38ba8),
        .info = RGB(0x89b4fa),
        .tone_sky = RGB(0x89b4fa),
        .tone_teal = RGB(0x94e2d5),
        .tone_green = RGB(0xa6e3a1),
        .tone_amber = RGB(0xf9e2af),
        .tone_rose = RGB(0xf38ba8),
        .tone_orchid = RGB(0xf5c2e7),
        .tone_violet = RGB(0xcba6f7),
        .scrim = RGBA(0x0b0b1496u),
        .series = {
            RGB(0xcba6f7), RGB(0xfab387), RGB(0x94e2d5),
            RGB(0x89b4fa), RGB(0xf9e2af), RGB(0xf38ba8),
        },
        .term_bg = RGB(0x1e1e2e),
        .term_fg = RGB(0xcdd6f4),
        .term_cursor = RGB(0xf5e0dc),
        .term_selection = RGBA(0x585b70a0u),
        .term_ansi = {
            0x45475a, 0xf38ba8, 0xa6e3a1, 0xf9e2af, 0x89b4fa, 0xf5c2e7, 0x94e2d5, 0xbac2de,
            0x585b70, 0xf38ba8, 0xa6e3a1, 0xf9e2af, 0x89b4fa, 0xf5c2e7, 0x94e2d5, 0xa6adc8,
        },
    },

    [APP_THEME_DRACULA] = {
        .mode = APP_THEME_DRACULA,
        .id = "dracula",
        .label = "Dracula",
        .palette_title = "Theme: Dracula",
        .icon = CUI_ICON_MOON,
        .is_dark = true,
        .has_accent = true,
        .chrome_bg = RGB(0x21222c),
        .chrome_input_bg = RGB(0x2a2c38),
        .background = RGB(0x282a36),
        .surface = RGB(0x2f3241),
        .surface_raised = RGB(0x36394a),
        .surface_muted = RGB(0x3d4054),
        .foreground = RGB(0xf8f8f2),
        .text_secondary = RGB(0xcbd0e6),
        .text_muted = RGB(0x8594c7),
        .border = RGB(0x44475a),
        .border_subtle = RGB(0x353848),
        .border_strong = RGB(0x6272a4),
        .accent = RGB(0xbd93f9),
        .accent_strong = RGB(0xd2b3ff),
        .accent_subtle = RGBA(0xbd93f933u),
        .accent_foreground = RGB(0x1d1e28),
        .focus_ring = RGBA(0xbd93f9ccu),
        .control_on = RGB(0xbd93f9),
        .control_glyph = RGB(0x1d1e28),
        .control_track = RGB(0x44475a),
        .control_track_hover = RGB(0x52566e),
        .control_thumb = RGB(0xf8f8f2),
        .control_thumb_on = RGB(0x1d1e28),
        .success = RGB(0x50fa7b),
        .warning = RGB(0xf1fa8c),
        .danger = RGB(0xff5555),
        .info = RGB(0x8be9fd),
        .tone_sky = RGB(0x8be9fd),
        .tone_teal = RGB(0x8be9fd),
        .tone_green = RGB(0x50fa7b),
        .tone_amber = RGB(0xf1fa8c),
        .tone_rose = RGB(0xff5555),
        .tone_orchid = RGB(0xff79c6),
        .tone_violet = RGB(0xbd93f9),
        .scrim = RGBA(0x0d0e1496u),
        .series = {
            RGB(0xbd93f9), RGB(0xffb86c), RGB(0x50fa7b),
            RGB(0x8be9fd), RGB(0xf1fa8c), RGB(0xff79c6),
        },
        .term_bg = RGB(0x282a36),
        .term_fg = RGB(0xf8f8f2),
        .term_cursor = RGB(0xf8f8f2),
        .term_selection = RGBA(0x44475ab4u),
        .term_ansi = {
            0x21222c, 0xff5555, 0x50fa7b, 0xf1fa8c, 0xbd93f9, 0xff79c6, 0x8be9fd, 0xf8f8f2,
            0x6272a4, 0xff6e6e, 0x69ff94, 0xffffa5, 0xd6acff, 0xff92df, 0xa4ffff, 0xffffff,
        },
    },

    [APP_THEME_NORD] = {
        .mode = APP_THEME_NORD,
        .id = "nord",
        .label = "Nord",
        .palette_title = "Theme: Nord",
        .icon = CUI_ICON_MOON,
        .is_dark = true,
        .has_accent = true,
        .chrome_bg = RGB(0x272c36),
        .chrome_input_bg = RGB(0x323846),
        .background = RGB(0x2e3440),
        .surface = RGB(0x353c4a),
        .surface_raised = RGB(0x3b4252),
        .surface_muted = RGB(0x434c5e),
        .foreground = RGB(0xeceff4),
        .text_secondary = RGB(0xd8dee9),
        .text_muted = RGB(0x909cb3),
        .border = RGB(0x434c5e),
        .border_subtle = RGB(0x373e4d),
        .border_strong = RGB(0x5e6a82),
        .accent = RGB(0x88c0d0),
        .accent_strong = RGB(0xa0d1df),
        .accent_subtle = RGBA(0x88c0d033u),
        .accent_foreground = RGB(0x242933),
        .focus_ring = RGBA(0x88c0d0ccu),
        .control_on = RGB(0x88c0d0),
        .control_glyph = RGB(0x242933),
        .control_track = RGB(0x4c566a),
        .control_track_hover = RGB(0x5c677d),
        .control_thumb = RGB(0xeceff4),
        .control_thumb_on = RGB(0x242933),
        .success = RGB(0xa3be8c),
        .warning = RGB(0xebcb8b),
        .danger = RGB(0xd06e77),
        .info = RGB(0x81a1c1),
        .tone_sky = RGB(0x81a1c1),
        .tone_teal = RGB(0x8fbcbb),
        .tone_green = RGB(0xa3be8c),
        .tone_amber = RGB(0xebcb8b),
        .tone_rose = RGB(0xd08770),
        .tone_orchid = RGB(0xb48ead),
        .tone_violet = RGB(0xb48ead),
        .scrim = RGBA(0x14182096u),
        .series = {
            RGB(0x88c0d0), RGB(0xd08770), RGB(0xa3be8c),
            RGB(0x81a1c1), RGB(0xebcb8b), RGB(0xb48ead),
        },
        .term_bg = RGB(0x2e3440),
        .term_fg = RGB(0xd8dee9),
        .term_cursor = RGB(0xd8dee9),
        .term_selection = RGBA(0x434c5ed2u),
        .term_ansi = {
            0x3b4252, 0xbf616a, 0xa3be8c, 0xebcb8b, 0x81a1c1, 0xb48ead, 0x88c0d0, 0xe5e9f0,
            0x4c566a, 0xbf616a, 0xa3be8c, 0xebcb8b, 0x81a1c1, 0xb48ead, 0x8fbcbb, 0xeceff4,
        },
    },

    [APP_THEME_GRUVBOX_DARK] = {
        .mode = APP_THEME_GRUVBOX_DARK,
        .id = "gruvbox_dark",
        .label = "Gruvbox Dark",
        .palette_title = "Theme: Gruvbox Dark",
        .icon = CUI_ICON_MOON,
        .is_dark = true,
        .has_accent = true,
        .chrome_bg = RGB(0x1d2021),
        .chrome_input_bg = RGB(0x282828),
        .background = RGB(0x282828),
        .surface = RGB(0x32302f),
        .surface_raised = RGB(0x3c3836),
        .surface_muted = RGB(0x46403c),
        .foreground = RGB(0xebdbb2),
        .text_secondary = RGB(0xd5c4a1),
        .text_muted = RGB(0xa89984),
        .border = RGB(0x47403c),
        .border_subtle = RGB(0x363230),
        .border_strong = RGB(0x665c54),
        .accent = RGB(0xe8b030),
        .accent_strong = RGB(0xfabd2f),
        .accent_subtle = RGBA(0xe8b03033u),
        .accent_foreground = RGB(0x1d2021),
        .focus_ring = RGBA(0xfabd2fccu),
        .control_on = RGB(0xd79921),
        .control_glyph = RGB(0x1d2021),
        .control_track = RGB(0x504945),
        .control_track_hover = RGB(0x665c54),
        .control_thumb = RGB(0xebdbb2),
        .control_thumb_on = RGB(0x1d2021),
        .success = RGB(0xb8bb26),
        .warning = RGB(0xfabd2f),
        .danger = RGB(0xfb4934),
        .info = RGB(0x83a598),
        .tone_sky = RGB(0x83a598),
        .tone_teal = RGB(0x8ec07c),
        .tone_green = RGB(0xb8bb26),
        .tone_amber = RGB(0xfabd2f),
        .tone_rose = RGB(0xfe8019),
        .tone_orchid = RGB(0xd3869b),
        .tone_violet = RGB(0xd3869b),
        .scrim = RGBA(0x0f0e0e96u),
        .series = {
            RGB(0xfabd2f), RGB(0xfe8019), RGB(0x8ec07c),
            RGB(0x83a598), RGB(0xb8bb26), RGB(0xd3869b),
        },
        .term_bg = RGB(0x282828),
        .term_fg = RGB(0xebdbb2),
        .term_cursor = RGB(0xebdbb2),
        .term_selection = RGBA(0x504945c8u),
        .term_ansi = {
            0x282828, 0xcc241d, 0x98971a, 0xd79921, 0x458588, 0xb16286, 0x689d6a, 0xa89984,
            0x928374, 0xfb4934, 0xb8bb26, 0xfabd2f, 0x83a598, 0xd3869b, 0x8ec07c, 0xebdbb2,
        },
    },

    [APP_THEME_ONE_DARK] = {
        .mode = APP_THEME_ONE_DARK,
        .id = "one_dark",
        .label = "One Dark",
        .palette_title = "Theme: One Dark",
        .icon = CUI_ICON_MOON,
        .is_dark = true,
        .has_accent = true,
        .chrome_bg = RGB(0x21252b),
        .chrome_input_bg = RGB(0x282c34),
        .background = RGB(0x282c34),
        .surface = RGB(0x2c313c),
        .surface_raised = RGB(0x333945),
        .surface_muted = RGB(0x3a404d),
        .foreground = RGB(0xdce1ea),
        .text_secondary = RGB(0xabb2bf),
        .text_muted = RGB(0x7c8496),
        .border = RGB(0x3a404d),
        .border_subtle = RGB(0x2f343f),
        .border_strong = RGB(0x545d6e),
        .accent = RGB(0x61afef),
        .accent_strong = RGB(0x82c2f7),
        .accent_subtle = RGBA(0x61afef33u),
        .accent_foreground = RGB(0x1b1f26),
        .focus_ring = RGBA(0x61afefccu),
        .control_on = RGB(0x61afef),
        .control_glyph = RGB(0x1b1f26),
        .control_track = RGB(0x454c59),
        .control_track_hover = RGB(0x545d6e),
        .control_thumb = RGB(0xdce1ea),
        .control_thumb_on = RGB(0x1b1f26),
        .success = RGB(0x98c379),
        .warning = RGB(0xe5c07b),
        .danger = RGB(0xe06c75),
        .info = RGB(0x61afef),
        .tone_sky = RGB(0x61afef),
        .tone_teal = RGB(0x56b6c2),
        .tone_green = RGB(0x98c379),
        .tone_amber = RGB(0xe5c07b),
        .tone_rose = RGB(0xe06c75),
        .tone_orchid = RGB(0xc678dd),
        .tone_violet = RGB(0xc678dd),
        .scrim = RGBA(0x0d101496u),
        .series = {
            RGB(0x61afef), RGB(0xd19a66), RGB(0x98c379),
            RGB(0xc678dd), RGB(0xe5c07b), RGB(0xe06c75),
        },
        .term_bg = RGB(0x282c34),
        .term_fg = RGB(0xabb2bf),
        .term_cursor = RGB(0x528bff),
        .term_selection = RGBA(0x3e4451c8u),
        .term_ansi = {
            0x282c34, 0xe06c75, 0x98c379, 0xe5c07b, 0x61afef, 0xc678dd, 0x56b6c2, 0xabb2bf,
            0x5c6370, 0xe06c75, 0x98c379, 0xe5c07b, 0x61afef, 0xc678dd, 0x56b6c2, 0xdce1ea,
        },
    },

    [APP_THEME_SOLARIZED_DARK] = {
        .mode = APP_THEME_SOLARIZED_DARK,
        .id = "solarized_dark",
        .label = "Solarized Dark",
        .palette_title = "Theme: Solarized Dark",
        .icon = CUI_ICON_MOON,
        .is_dark = true,
        .has_accent = true,
        .chrome_bg = RGB(0x00212b),
        .chrome_input_bg = RGB(0x073642),
        .background = RGB(0x002b36),
        .surface = RGB(0x073642),
        .surface_raised = RGB(0x0d414e),
        .surface_muted = RGB(0x124957),
        .foreground = RGB(0xeee8d5),
        .text_secondary = RGB(0x93a1a1),
        .text_muted = RGB(0x6c828a),
        .border = RGB(0x134856),
        .border_subtle = RGB(0x0a3a47),
        .border_strong = RGB(0x2b606e),
        .accent = RGB(0x2aa198),
        .accent_strong = RGB(0x3dbab0),
        .accent_subtle = RGBA(0x2aa19833u),
        .accent_foreground = RGB(0x00212b),
        .focus_ring = RGBA(0x2aa198ccu),
        .control_on = RGB(0x2aa198),
        .control_glyph = RGB(0x00212b),
        .control_track = RGB(0x184f5d),
        .control_track_hover = RGB(0x23606f),
        .control_thumb = RGB(0xeee8d5),
        .control_thumb_on = RGB(0x00212b),
        .success = RGB(0x859900),
        .warning = RGB(0xb58900),
        .danger = RGB(0xea4c46),
        .info = RGB(0x268bd2),
        .tone_sky = RGB(0x268bd2),
        .tone_teal = RGB(0x2aa198),
        .tone_green = RGB(0x859900),
        .tone_amber = RGB(0xb58900),
        .tone_rose = RGB(0xcb4b16),
        .tone_orchid = RGB(0xd33682),
        .tone_violet = RGB(0x6c71c4),
        .scrim = RGBA(0x001318a0u),
        .series = {
            RGB(0x2aa198), RGB(0xcb4b16), RGB(0x859900),
            RGB(0x268bd2), RGB(0xb58900), RGB(0xd33682),
        },
        .term_bg = RGB(0x002b36),
        .term_fg = RGB(0x839496),
        .term_cursor = RGB(0x93a1a1),
        .term_selection = RGBA(0x073642dcu),
        .term_ansi = {
            0x073642, 0xdc322f, 0x859900, 0xb58900, 0x268bd2, 0xd33682, 0x2aa198, 0xeee8d5,
            0x002b36, 0xcb4b16, 0x586e75, 0x657b83, 0x839496, 0x6c71c4, 0x93a1a1, 0xfdf6e3,
        },
    },

    [APP_THEME_CATPPUCCIN_LATTE] = {
        .mode = APP_THEME_CATPPUCCIN_LATTE,
        .id = "catppuccin_latte",
        .label = "Catppuccin Latte",
        .palette_title = "Theme: Catppuccin Latte",
        .icon = CUI_ICON_SUN,
        .is_dark = false,
        .has_accent = true,
        .chrome_bg = RGB(0xe6e9ef),
        .chrome_input_bg = RGB(0xffffff),
        .background = RGB(0xeff1f5),
        .surface = RGB(0xf8f9fc),
        .surface_raised = RGB(0xffffff),
        .surface_muted = RGB(0xdce0e8),
        .foreground = RGB(0x4c4f69),
        .text_secondary = RGB(0x5c5f77),
        .text_muted = RGB(0x7c7f93),
        .border = RGB(0xccd0da),
        .border_subtle = RGB(0xdce0e8),
        .border_strong = RGB(0x9ca0b0),
        .accent = RGB(0x8839ef),
        .accent_strong = RGB(0x7227d6),
        .accent_subtle = RGBA(0x8839ef22u),
        .accent_foreground = RGB(0xffffff),
        .focus_ring = RGBA(0x8839ef99u),
        .control_on = RGB(0x8839ef),
        .control_glyph = RGB(0xffffff),
        .control_track = RGB(0xccd0da),
        .control_track_hover = RGB(0xbcc0cc),
        .control_thumb = RGB(0xffffff),
        .control_thumb_on = RGB(0xffffff),
        .success = RGB(0x40a02b),
        .warning = RGB(0xb86e0c),
        .danger = RGB(0xd20f39),
        .info = RGB(0x1e66f5),
        .tone_sky = RGB(0x1e66f5),
        .tone_teal = RGB(0x179299),
        .tone_green = RGB(0x40a02b),
        .tone_amber = RGB(0xb86e0c),
        .tone_rose = RGB(0xe64553),
        .tone_orchid = RGB(0xea76cb),
        .tone_violet = RGB(0x8839ef),
        .scrim = RGBA(0x1e1e2e4cu),
        .series = {
            RGB(0x8839ef), RGB(0xfe640b), RGB(0x40a02b),
            RGB(0x1e66f5), RGB(0xdf8e1d), RGB(0xd20f39),
        },
        .term_bg = RGB(0xeff1f5),
        .term_fg = RGB(0x4c4f69),
        .term_cursor = RGB(0xdc8a78),
        .term_selection = RGBA(0xacb0be88u),
        .term_ansi = {
            0x5c5f77, 0xd20f39, 0x40a02b, 0xdf8e1d, 0x1e66f5, 0xea76cb, 0x179299, 0xacb0be,
            0x6c6f85, 0xd20f39, 0x40a02b, 0xdf8e1d, 0x1e66f5, 0xea76cb, 0x179299, 0xbcc0cc,
        },
    },

    [APP_THEME_SOLARIZED_LIGHT] = {
        .mode = APP_THEME_SOLARIZED_LIGHT,
        .id = "solarized_light",
        .label = "Solarized Light",
        .palette_title = "Theme: Solarized Light",
        .icon = CUI_ICON_SUN,
        .is_dark = false,
        .has_accent = true,
        .chrome_bg = RGB(0xeee8d5),
        .chrome_input_bg = RGB(0xfdf6e3),
        .background = RGB(0xfdf6e3),
        .surface = RGB(0xfffbf0),
        .surface_raised = RGB(0xfffdf6),
        .surface_muted = RGB(0xeee8d5),
        .foreground = RGB(0x3d5259),
        .text_secondary = RGB(0x52676e),
        .text_muted = RGB(0x697c80),
        .border = RGB(0xdcd4be),
        .border_subtle = RGB(0xeae2cc),
        .border_strong = RGB(0xb3aa93),
        .accent = RGB(0x1e77b8),
        .accent_strong = RGB(0x165f96),
        .accent_subtle = RGBA(0x1e77b822u),
        .accent_foreground = RGB(0xffffff),
        .focus_ring = RGBA(0x1e77b899u),
        .control_on = RGB(0x1e77b8),
        .control_glyph = RGB(0xffffff),
        .control_track = RGB(0xdcd4be),
        .control_track_hover = RGB(0xcdc4ac),
        .control_thumb = RGB(0xfffdf6),
        .control_thumb_on = RGB(0xffffff),
        .success = RGB(0x6f8200),
        .warning = RGB(0xb58900),
        .danger = RGB(0xdc322f),
        .info = RGB(0x1e77b8),
        .tone_sky = RGB(0x1e77b8),
        .tone_teal = RGB(0x2aa198),
        .tone_green = RGB(0x6f8200),
        .tone_amber = RGB(0xb58900),
        .tone_rose = RGB(0xcb4b16),
        .tone_orchid = RGB(0xd33682),
        .tone_violet = RGB(0x6c71c4),
        .scrim = RGBA(0x241e104cu),
        .series = {
            RGB(0x1e77b8), RGB(0xcb4b16), RGB(0x6f8200),
            RGB(0x6c71c4), RGB(0xb58900), RGB(0xd33682),
        },
        .term_bg = RGB(0xfdf6e3),
        .term_fg = RGB(0x586e75),
        .term_cursor = RGB(0x586e75),
        .term_selection = RGBA(0xeee8d5dcu),
        .term_ansi = {
            0x073642, 0xdc322f, 0x859900, 0xb58900, 0x268bd2, 0xd33682, 0x2aa198, 0xeee8d5,
            0x002b36, 0xcb4b16, 0x586e75, 0x657b83, 0x839496, 0x6c71c4, 0x93a1a1, 0xfdf6e3,
        },
    },
};

static const app_theme_mode k_display_order[APP_THEME_COUNT] = {
    APP_THEME_SYSTEM,
    APP_THEME_DARK,
    APP_THEME_LIGHT,
    APP_THEME_TOKYO_NIGHT,
    APP_THEME_CATPPUCCIN_MOCHA,
    APP_THEME_DRACULA,
    APP_THEME_NORD,
    APP_THEME_GRUVBOX_DARK,
    APP_THEME_ONE_DARK,
    APP_THEME_SOLARIZED_DARK,
    APP_THEME_CATPPUCCIN_LATTE,
    APP_THEME_SOLARIZED_LIGHT,
};

static cui_ctx *g_active_theme_ui = NULL;
static app_theme_mode g_active_resolved_theme = APP_THEME_DARK;

typedef struct {
    uint32_t accent, strong;
    uint8_t subtle_a;
    uint32_t fg;
    uint32_t d_accent, d_strong;
    uint8_t d_subtle_a;
    uint32_t d_fg;
    uint32_t control_on, control_glyph;
    uint32_t d_control_on, d_control_glyph;
} app_accent_spec;

/* Mirrors Better-C-UI's built-in accent table so theme + custom accent changes
 * take effect immediately on ui->theme without waiting on cui__theme_update. */
static const app_accent_spec k_accent_specs[CUI_ACCENT_COUNT] = {
    [CUI_ACCENT_VIOLET] = { 0x7747ff, 0x5528ce, 0x21, 0xffffff, 0xa78bff, 0xc7b7ff, 0x38, 0x15102b, 0x7747ff, 0xffffff, 0x8a66ff, 0xffffff },
    [CUI_ACCENT_BLUE]   = { 0x0562ef, 0x074db7, 0x1f, 0xffffff, 0x6ba3ff, 0xa4c7ff, 0x38, 0x0b1526, 0x0562ef, 0xffffff, 0x3b82f6, 0xffffff },
    [CUI_ACCENT_GREEN]  = { 0x00864b, 0x006c36, 0x21, 0xffffff, 0x53dca6, 0x93efd0, 0x33, 0x102016, 0x00864b, 0xffffff, 0x1fae78, 0xffffff },
    [CUI_ACCENT_AMBER]  = { 0xf3ad20, 0x9c6300, 0x29, 0x20190d, 0xffcb62, 0xffe0a1, 0x33, 0x20190d, 0xeda11a, 0x2a1c03, 0xe8a52a, 0x241803 },
    [CUI_ACCENT_ORANGE] = { 0xc25300, 0xa43d00, 0x21, 0xffffff, 0xffad5e, 0xffd0a0, 0x33, 0x17130f, 0xc25300, 0xffffff, 0xef873a, 0xffffff },
    [CUI_ACCENT_CORAL]  = { 0xd1403a, 0xb12926, 0x24, 0xffffff, 0xff9386, 0xffc1ba, 0x33, 0x21110f, 0xd1403a, 0xffffff, 0xec6a60, 0xffffff },
    [CUI_ACCENT_ROSE]   = { 0xd23286, 0xb2186e, 0x24, 0xffffff, 0xff8bc5, 0xffc0df, 0x33, 0x250f1b, 0xd23286, 0xffffff, 0xe457a0, 0xffffff },
};

static cui_color rgb_alpha(uint32_t hex, uint8_t a) {
    return (cui_color){ (uint8_t)(hex >> 16), (uint8_t)(hex >> 8), (uint8_t)hex, a };
}

cui_color app_theme_accent_color(bool is_dark, cui_accent accent) {
    if ((int)accent > CUI_ACCENT_NEUTRAL && (int)accent < CUI_ACCENT_COUNT) {
        const app_accent_spec *a = &k_accent_specs[accent];
        return CUI_RGB(is_dark ? a->d_accent : a->accent);
    }
    return is_dark ? k_theme_specs[APP_THEME_DARK].info : k_theme_specs[APP_THEME_LIGHT].info;
}

const app_theme_spec *app_theme_spec_get(app_theme_mode mode) {
    if (mode < 0 || mode >= APP_THEME_COUNT) return &k_theme_specs[APP_THEME_DARK];
    return &k_theme_specs[mode];
}

const app_theme_mode *app_theme_display_order(int *out_count) {
    if (out_count) *out_count = APP_THEME_COUNT;
    return k_display_order;
}

void app_theme_apply(cui_ctx *ui, app_theme_mode resolved_mode, cui_accent accent) {
    if (!ui) return;
    if (resolved_mode <= APP_THEME_SYSTEM || resolved_mode >= APP_THEME_COUNT) {
        resolved_mode = (cui_get_theme_mode(ui) == CUI_THEME_DARK)
            ? APP_THEME_DARK : APP_THEME_LIGHT;
    }

    const app_theme_spec *s = &k_theme_specs[resolved_mode];
    g_active_theme_ui = ui;
    g_active_resolved_theme = resolved_mode;

    cui_theme *t = cui_theme_get(ui);
    cui_color *c = t->colors;

    c[CUI_TOKEN_BACKGROUND]          = s->background;
    c[CUI_TOKEN_SURFACE]             = s->surface;
    c[CUI_TOKEN_SURFACE_RAISED]      = s->surface_raised;
    c[CUI_TOKEN_SURFACE_MUTED]       = s->surface_muted;
    c[CUI_TOKEN_FOREGROUND]          = s->foreground;
    c[CUI_TOKEN_TEXT_SECONDARY]      = s->text_secondary;
    c[CUI_TOKEN_TEXT_MUTED]          = s->text_muted;
    c[CUI_TOKEN_BORDER]              = s->border;
    c[CUI_TOKEN_BORDER_SUBTLE]       = s->border_subtle;
    c[CUI_TOKEN_BORDER_STRONG]       = s->border_strong;
    c[CUI_TOKEN_CONTROL_TRACK]       = s->control_track;
    c[CUI_TOKEN_CONTROL_TRACK_HOVER] = s->control_track_hover;
    c[CUI_TOKEN_CONTROL_THUMB]       = s->control_thumb;

    c[CUI_TOKEN_SUCCESS] = s->success;
    c[CUI_TOKEN_WARNING] = s->warning;
    c[CUI_TOKEN_DANGER]  = s->danger;
    c[CUI_TOKEN_INFO]    = s->info;

    t->tone_sky    = s->tone_sky;
    t->tone_teal   = s->tone_teal;
    t->tone_green  = s->tone_green;
    t->tone_amber  = s->tone_amber;
    t->tone_rose   = s->tone_rose;
    t->tone_orchid = s->tone_orchid;
    t->tone_violet = s->tone_violet;

    c[CUI_TOKEN_HOVER]  = cui_alpha(s->foreground, s->is_dark ? 0.055f : 0.05f);
    c[CUI_TOKEN_ACTIVE] = cui_alpha(s->foreground, s->is_dark ? 0.085f : 0.075f);
    c[CUI_TOKEN_SCRIM]  = s->scrim;

    if (accent == CUI_ACCENT_NEUTRAL || (int)accent < 0 || (int)accent >= CUI_ACCENT_COUNT) {
        c[CUI_TOKEN_ACCENT]            = s->accent;
        c[CUI_TOKEN_ACCENT_STRONG]     = s->accent_strong;
        c[CUI_TOKEN_ACCENT_SUBTLE]     = s->accent_subtle;
        c[CUI_TOKEN_ACCENT_FOREGROUND] = s->accent_foreground;
        c[CUI_TOKEN_CONTROL_ON]        = s->control_on;
        c[CUI_TOKEN_CONTROL_GLYPH]     = s->control_glyph;
        c[CUI_TOKEN_CONTROL_THUMB_ON]  = s->control_thumb_on;
        c[CUI_TOKEN_FOCUS_RING]        = s->focus_ring;
        for (int i = 0; i < 6; ++i) {
            c[CUI_TOKEN_SERIES_1 + i] = s->series[i];
        }
    } else {
        const app_accent_spec *a = &k_accent_specs[accent];
        uint32_t glyph = s->is_dark ? a->d_control_glyph : a->control_glyph;
        c[CUI_TOKEN_ACCENT]            = CUI_RGB(s->is_dark ? a->d_accent : a->accent);
        c[CUI_TOKEN_ACCENT_STRONG]     = CUI_RGB(s->is_dark ? a->d_strong : a->strong);
        c[CUI_TOKEN_ACCENT_SUBTLE]     = rgb_alpha(a->accent, s->is_dark ? a->d_subtle_a : a->subtle_a);
        c[CUI_TOKEN_ACCENT_FOREGROUND] = CUI_RGB(s->is_dark ? a->d_fg : a->fg);
        c[CUI_TOKEN_CONTROL_ON]        = CUI_RGB(s->is_dark ? a->d_control_on : a->control_on);
        c[CUI_TOKEN_CONTROL_GLYPH]     = CUI_RGB(glyph);
        c[CUI_TOKEN_CONTROL_THUMB_ON]  = CUI_RGB(glyph);
        c[CUI_TOKEN_FOCUS_RING]        = cui_mix(c[CUI_TOKEN_ACCENT], s->background,
                                                 s->is_dark ? 0.35f : 0.45f);
        for (int i = 0; i < 6; ++i) {
            c[CUI_TOKEN_SERIES_1 + i] = s->series[i];
        }
        c[CUI_TOKEN_SERIES_1] = c[CUI_TOKEN_ACCENT];
    }
}

const app_theme_spec *app_theme_current(cui_ctx *ui) {
    if (ui && ui == g_active_theme_ui &&
        g_active_resolved_theme > APP_THEME_SYSTEM &&
        g_active_resolved_theme < APP_THEME_COUNT) {
        return &k_theme_specs[g_active_resolved_theme];
    }
    bool dark = ui ? (cui_get_theme_mode(ui) == CUI_THEME_DARK) : true;
    return &k_theme_specs[dark ? APP_THEME_DARK : APP_THEME_LIGHT];
}

bool app_theme_has_accent(cui_ctx *ui) {
    if (!ui) return false;
    if (cui_get_accent(ui) != CUI_ACCENT_NEUTRAL) return true;
    const app_theme_spec *spec = app_theme_current(ui);
    return spec && spec->has_accent;
}
