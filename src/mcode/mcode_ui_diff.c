#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif

#include "mcode_ui_internal.h"
#include "mcode_file_icons.h"
#include "mcode_files.h"
#include "mcode_git.h"
#include "platform.h"

/* Built-in PNG decoder from Better-C-UI (stb_image, linked statically in cui::cui). */
extern unsigned char *cui__png_decode(const unsigned char *data, int len, int *w, int *h);
extern void cui__png_free(unsigned char *px);
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef __APPLE__
#define MCODE_MOD_LABEL "Cmd"
#else
#define MCODE_MOD_LABEL "Ctrl"
#endif

static bool rect_contains(cui_rect r, cui_vec2 p) {
    return r.w > 0.0f && r.h > 0.0f &&
           p.x >= r.x && p.x <= r.x + r.w &&
           p.y >= r.y && p.y <= r.y + r.h;
}

static cui_color right_sidebar_bg(cui_ctx *ui) {
    return mcode_ui_chrome_bg(ui);
}

static cui_color right_hover_bg(cui_ctx *ui, float strength) {
    cui_color base = right_sidebar_bg(ui);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    return cui_mix(base, fg, strength);
}

static bool draw_mini_icon_btn(cui_ctx *ui, const char *id, const char *icon,
                               float box_px, float icon_px, float radius,
                               bool hov, cui_color hov_bg, cui_color hov_color,
                               const char *tooltip) {
    bool clk = cui_card_begin(ui, &(cui_card_opts){
        .id = id, .width = CUI_PX(box_px), .height = CUI_PX(box_px), .pad = 1,
        .hoverable = true, .border = -1.0f, .radius = radius,
        .bg = hov ? hov_bg : CUI_RGBA(0x00000001u),
    });
    cui_box(ui, .width = CUI_FILL, .height = CUI_FILL,
            .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
        cui_icon(ui, icon, icon_px, hov ? hov_color : CUI_COLOR_TEXT_MUTED);
    }
    cui_card_end(ui);
    if (tooltip) cui_tooltip(ui, tooltip);
    return clk;
}

static const char *path_basename(const char *path) {
    if (!path) return "";
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
    return slash ? slash + 1 : path;
}

void mcode_ui_split_path_dir_base(const char *path, char *dir_out, size_t dir_cap,
                                  const char **base_out) {
    if (dir_out && dir_cap) dir_out[0] = '\0';
    if (base_out) *base_out = path ? path : "";
    if (!path) return;
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
    if (slash) {
        if (base_out) *base_out = slash + 1;
        if (dir_out && dir_cap > 0) {
            size_t n = (size_t)(slash - path);
            if (n >= dir_cap) n = dir_cap - 1;
            memcpy(dir_out, path, n);
            dir_out[n] = '\0';
        }
    }
}

static const char *display_git_status_letter(const char *st, bool untracked) {
    if (untracked || (st && st[0] == '?')) return "U";
    if (!st || !st[0]) return "M";
    return st;
}

static cui_color color_for_git_status_char(cui_ctx *ui, char c) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    switch (c) {
    case 'M': return dark ? CUI_RGBA(0x5b9cf6ffu) : CUI_RGBA(0x2563ebffu);
    case 'A':
    case 'U':
    case '?': return dark ? CUI_RGBA(0x4ec970ffu) : CUI_RGBA(0x16a34affu);
    case 'D': return dark ? CUI_RGBA(0xf16c6cffu) : CUI_RGBA(0xdc2626ffu);
    case 'R': return dark ? CUI_RGBA(0x38bdf8ffu) : CUI_RGBA(0x0284c7ffu);
    case 'C': return dark ? CUI_RGBA(0xf59e0bffu) : CUI_RGBA(0xd97706ffu);
    default:  return cui_color_of(ui, CUI_COLOR_TEXT_MUTED);
    }
}

static bool str_eq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static bool str_starts_ci(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (!*s || tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return false;
        ++s;
        ++prefix;
    }
    return true;
}

static bool str_ends_ci(const char *s, const char *suffix) {
    if (!s || !suffix) return false;
    size_t sl = strlen(s), sufl = strlen(suffix);
    if (sl < sufl) return false;
    return str_eq_ci(s + (sl - sufl), suffix);
}

typedef struct {
    const char *ext;
    mcode_file_icon_id icon;
} file_ext_icon_rule;

static const file_ext_icon_rule k_file_ext_rules[] = {
    /* C / C++ / Objective-C */
    { "c",   MCODE_FICON_C },
    { "h",   MCODE_FICON_H },
    { "hpp", MCODE_FICON_HPP },
    { "hh",  MCODE_FICON_HPP },
    { "hxx", MCODE_FICON_HPP },
    { "inl", MCODE_FICON_HPP },
    { "cpp", MCODE_FICON_CPP },
    { "cc",  MCODE_FICON_CPP },
    { "cxx", MCODE_FICON_CPP },
    { "m",   MCODE_FICON_OBJECTIVE_C },
    { "mm",  MCODE_FICON_OBJECTIVE_CPP },

    /* JavaScript / TypeScript */
    { "js",  MCODE_FICON_JAVASCRIPT },
    { "mjs", MCODE_FICON_JAVASCRIPT },
    { "cjs", MCODE_FICON_JAVASCRIPT },
    { "jsx", MCODE_FICON_REACT },
    { "ts",  MCODE_FICON_TYPESCRIPT },
    { "mts", MCODE_FICON_TYPESCRIPT },
    { "cts", MCODE_FICON_TYPESCRIPT },
    { "tsx", MCODE_FICON_REACT_TS },

    /* Web frameworks, markup & templates */
    { "vue",        MCODE_FICON_VUE },
    { "svelte",     MCODE_FICON_SVELTE },
    { "astro",      MCODE_FICON_ASTRO },
    { "html",       MCODE_FICON_HTML },
    { "htm",        MCODE_FICON_HTML },
    { "xhtml",      MCODE_FICON_HTML },
    { "twig",       MCODE_FICON_TWIG },
    { "hbs",        MCODE_FICON_HANDLEBARS },
    { "handlebars", MCODE_FICON_HANDLEBARS },
    { "mustache",   MCODE_FICON_HANDLEBARS },
    { "ejs",        MCODE_FICON_EJS },
    { "pug",        MCODE_FICON_PUG },
    { "jade",       MCODE_FICON_PUG },
    { "liquid",     MCODE_FICON_LIQUID },
    { "jinja",      MCODE_FICON_JINJA },
    { "jinja2",     MCODE_FICON_JINJA },
    { "j2",         MCODE_FICON_JINJA },
    { "njk",        MCODE_FICON_JINJA },
    { "haml",       MCODE_FICON_HAML },
    { "slim",       MCODE_FICON_HAML },

    /* Stylesheets */
    { "css",  MCODE_FICON_CSS },
    { "pcss", MCODE_FICON_CSS },
    { "scss", MCODE_FICON_SASS },
    { "sass", MCODE_FICON_SASS },
    { "less", MCODE_FICON_LESS },
    { "styl", MCODE_FICON_STYLUS },

    /* PHP */
    { "php",   MCODE_FICON_PHP },
    { "phtml", MCODE_FICON_PHP },
    { "phps",  MCODE_FICON_PHP },

    /* Python & Notebooks */
    { "py",    MCODE_FICON_PYTHON },
    { "pyi",   MCODE_FICON_PYTHON },
    { "pyw",   MCODE_FICON_PYTHON },
    { "ipynb", MCODE_FICON_JUPYTER },

    /* Rust / Go / Zig */
    { "rs",  MCODE_FICON_RUST },
    { "go",  MCODE_FICON_GO },
    { "zig", MCODE_FICON_ZIG },
    { "zon", MCODE_FICON_ZIG },

    /* JVM / Mobile */
    { "java",   MCODE_FICON_JAVA },
    { "kt",     MCODE_FICON_KOTLIN },
    { "kts",    MCODE_FICON_KOTLIN },
    { "scala",  MCODE_FICON_SCALA },
    { "sc",     MCODE_FICON_SCALA },
    { "groovy", MCODE_FICON_GROOVY },
    { "gradle", MCODE_FICON_GRADLE },
    { "swift",  MCODE_FICON_SWIFT },
    { "dart",   MCODE_FICON_DART },

    /* .NET */
    { "cs",     MCODE_FICON_CSHARP },
    { "csx",    MCODE_FICON_CSHARP },
    { "fs",     MCODE_FICON_FSHARP },
    { "fsi",    MCODE_FICON_FSHARP },
    { "fsx",    MCODE_FICON_FSHARP },
    { "vb",     MCODE_FICON_VISUALSTUDIO },
    { "sln",    MCODE_FICON_VISUALSTUDIO },
    { "csproj", MCODE_FICON_VISUALSTUDIO },
    { "vbproj", MCODE_FICON_VISUALSTUDIO },
    { "fsproj", MCODE_FICON_VISUALSTUDIO },

    /* Ruby / Elixir / Erlang / Lua / Perl / R / Functional / Misc */
    { "rb",      MCODE_FICON_RUBY },
    { "erb",     MCODE_FICON_RUBY },
    { "rake",    MCODE_FICON_RUBY },
    { "gemspec", MCODE_FICON_RUBY },
    { "ex",      MCODE_FICON_ELIXIR },
    { "exs",     MCODE_FICON_ELIXIR },
    { "eex",     MCODE_FICON_ELIXIR },
    { "heex",    MCODE_FICON_ELIXIR },
    { "erl",     MCODE_FICON_ERLANG },
    { "hrl",     MCODE_FICON_ERLANG },
    { "lua",     MCODE_FICON_LUA },
    { "pl",      MCODE_FICON_PERL },
    { "pm",      MCODE_FICON_PERL },
    { "r",       MCODE_FICON_R },
    { "rmd",     MCODE_FICON_R },
    { "hs",      MCODE_FICON_HASKELL },
    { "lhs",     MCODE_FICON_HASKELL },
    { "ml",      MCODE_FICON_OCAML },
    { "mli",     MCODE_FICON_OCAML },
    { "clj",     MCODE_FICON_CLOJURE },
    { "cljs",    MCODE_FICON_CLOJURE },
    { "cljc",    MCODE_FICON_CLOJURE },
    { "edn",     MCODE_FICON_CLOJURE },
    { "jl",      MCODE_FICON_JULIA },
    { "nix",     MCODE_FICON_NIX },
    { "sol",     MCODE_FICON_SOLIDITY },

    /* SQL / Databases / Schemas / APIs */
    { "sql",     MCODE_FICON_DATABASE },
    { "psql",    MCODE_FICON_DATABASE },
    { "mysql",   MCODE_FICON_DATABASE },
    { "sqlite",  MCODE_FICON_DATABASE },
    { "sqlite3", MCODE_FICON_DATABASE },
    { "db",      MCODE_FICON_DATABASE },
    { "mdb",     MCODE_FICON_DATABASE },
    { "prisma",  MCODE_FICON_PRISMA },
    { "graphql", MCODE_FICON_GRAPHQL },
    { "gql",     MCODE_FICON_GRAPHQL },
    { "proto",   MCODE_FICON_PROTO },
    { "http",    MCODE_FICON_HTTP },
    { "rest",    MCODE_FICON_HTTP },

    /* JSON / Structured & Tabular Data */
    { "json",        MCODE_FICON_JSON },
    { "jsonc",       MCODE_FICON_JSON },
    { "json5",       MCODE_FICON_JSON },
    { "jsonl",       MCODE_FICON_JSON },
    { "ndjson",      MCODE_FICON_JSON },
    { "geojson",     MCODE_FICON_JSON },
    { "webmanifest", MCODE_FICON_JSON },
    { "csv",         MCODE_FICON_TABLE },
    { "tsv",         MCODE_FICON_TABLE },
    { "xls",         MCODE_FICON_TABLE },
    { "xlsx",        MCODE_FICON_TABLE },
    { "ods",         MCODE_FICON_TABLE },
    { "parquet",     MCODE_FICON_TABLE },

    /* Docs & Text */
    { "md",       MCODE_FICON_MARKDOWN },
    { "markdown", MCODE_FICON_MARKDOWN },
    { "rst",      MCODE_FICON_MARKDOWN },
    { "org",      MCODE_FICON_MARKDOWN },
    { "mdx",      MCODE_FICON_MDX },
    { "adoc",     MCODE_FICON_ASCIIDOC },
    { "asciidoc", MCODE_FICON_ASCIIDOC },
    { "tex",      MCODE_FICON_TEX },
    { "bib",      MCODE_FICON_TEX },
    { "pdf",      MCODE_FICON_PDF },
    { "doc",      MCODE_FICON_WORD },
    { "docx",     MCODE_FICON_WORD },
    { "odt",      MCODE_FICON_WORD },
    { "ppt",      MCODE_FICON_POWERPOINT },
    { "pptx",     MCODE_FICON_POWERPOINT },
    { "odp",      MCODE_FICON_POWERPOINT },
    { "log",      MCODE_FICON_LOG },
    { "todo",     MCODE_FICON_TODO },
    { "mmd",      MCODE_FICON_MERMAID },
    { "mermaid",  MCODE_FICON_MERMAID },
    { "excalidraw", MCODE_FICON_EXCALIDRAW },
    { "gmi",      MCODE_FICON_GEMINI },
    { "txt",      MCODE_FICON_DOCUMENT },
    { "rtf",      MCODE_FICON_DOCUMENT },

    /* Shell & Scripts */
    { "sh",   MCODE_FICON_CONSOLE },
    { "zsh",  MCODE_FICON_CONSOLE },
    { "bash", MCODE_FICON_CONSOLE },
    { "fish", MCODE_FICON_CONSOLE },
    { "ksh",  MCODE_FICON_CONSOLE },
    { "csh",  MCODE_FICON_CONSOLE },
    { "bat",  MCODE_FICON_CONSOLE },
    { "cmd",  MCODE_FICON_CONSOLE },
    { "ps1",  MCODE_FICON_POWERSHELL },
    { "psm1", MCODE_FICON_POWERSHELL },
    { "psd1", MCODE_FICON_POWERSHELL },

    /* Testing, Extra Languages, Game Engines & Editors */
    { "feature",        MCODE_FICON_CUCUMBER },
    { "features",       MCODE_FICON_CUCUMBER },
    { "nim",            MCODE_FICON_NIM },
    { "nims",           MCODE_FICON_NIM },
    { "nimble",         MCODE_FICON_NIM },
    { "gleam",          MCODE_FICON_GLEAM },
    { "unity",          MCODE_FICON_UNITY },
    { "prefab",         MCODE_FICON_UNITY },
    { "mat",            MCODE_FICON_UNITY },
    { "asset",          MCODE_FICON_UNITY },
    { "meta",           MCODE_FICON_UNITY },
    { "gd",             MCODE_FICON_GODOT },
    { "tscn",           MCODE_FICON_GODOT },
    { "tres",           MCODE_FICON_GODOT },
    { "gdshader",       MCODE_FICON_GODOT },
    { "blend",          MCODE_FICON_BLENDER },
    { "fbx",            MCODE_FICON_3D },
    { "gltf",           MCODE_FICON_3D },
    { "glb",            MCODE_FICON_3D },
    { "stl",            MCODE_FICON_3D },
    { "dae",            MCODE_FICON_3D },
    { "usdz",           MCODE_FICON_3D },
    { "usd",            MCODE_FICON_3D },
    { "ply",            MCODE_FICON_3D },
    { "vim",            MCODE_FICON_VIM },
    { "code-workspace", MCODE_FICON_VSCODE },
    { "vsix",           MCODE_FICON_VSCODE },

    /* Build, Containers, Config & Secrets */
    { "cmake",       MCODE_FICON_CMAKE },
    { "mk",          MCODE_FICON_MAKEFILE },
    { "mak",         MCODE_FICON_MAKEFILE },
    { "just",        MCODE_FICON_JUST },
    { "bazel",       MCODE_FICON_BAZEL },
    { "bzl",         MCODE_FICON_BAZEL },
    { "dockerfile",  MCODE_FICON_DOCKER },
    { "jenkinsfile", MCODE_FICON_JENKINS },
    { "lock",        MCODE_FICON_LOCK },
    { "env",         MCODE_FICON_TUNE },
    { "pem",         MCODE_FICON_KEY },
    { "key",         MCODE_FICON_KEY },
    { "pub",         MCODE_FICON_KEY },
    { "jks",         MCODE_FICON_KEY },
    { "keystore",    MCODE_FICON_KEY },
    { "crt",         MCODE_FICON_CERTIFICATE },
    { "cer",         MCODE_FICON_CERTIFICATE },
    { "pfx",         MCODE_FICON_CERTIFICATE },
    { "p12",         MCODE_FICON_CERTIFICATE },
    { "der",         MCODE_FICON_CERTIFICATE },
    { "diff",        MCODE_FICON_DIFF },
    { "patch",       MCODE_FICON_DIFF },
    { "yaml",        MCODE_FICON_YAML },
    { "yml",         MCODE_FICON_YAML },
    { "toml",        MCODE_FICON_TOML },
    { "xml",         MCODE_FICON_XML },
    { "xsd",         MCODE_FICON_XML },
    { "xsl",         MCODE_FICON_XML },
    { "xaml",        MCODE_FICON_XML },
    { "props",       MCODE_FICON_XML },
    { "targets",     MCODE_FICON_XML },
    { "plist",       MCODE_FICON_XML },
    { "tf",          MCODE_FICON_TERRAFORM },
    { "tfvars",      MCODE_FICON_TERRAFORM },
    { "hcl",         MCODE_FICON_HCL },
    { "nginx",       MCODE_FICON_NGINX },
    { "ini",         MCODE_FICON_SETTINGS },
    { "cfg",         MCODE_FICON_SETTINGS },
    { "conf",        MCODE_FICON_SETTINGS },
    { "config",      MCODE_FICON_SETTINGS },
    { "properties",  MCODE_FICON_SETTINGS },
    { "in",          MCODE_FICON_SETTINGS },
    { "rc",          MCODE_FICON_SETTINGS },
    { "desktop",     MCODE_FICON_SETTINGS },
    { "service",     MCODE_FICON_SETTINGS },

    /* Media, Design & Fonts */
    { "svg",    MCODE_FICON_SVG },
    { "fig",    MCODE_FICON_FIGMA },
    { "png",    MCODE_FICON_IMAGE },
    { "jpg",    MCODE_FICON_IMAGE },
    { "jpeg",   MCODE_FICON_IMAGE },
    { "gif",    MCODE_FICON_IMAGE },
    { "icns",   MCODE_FICON_IMAGE },
    { "ico",    MCODE_FICON_IMAGE },
    { "webp",   MCODE_FICON_IMAGE },
    { "bmp",    MCODE_FICON_IMAGE },
    { "tif",    MCODE_FICON_IMAGE },
    { "tiff",   MCODE_FICON_IMAGE },
    { "avif",   MCODE_FICON_IMAGE },
    { "heic",   MCODE_FICON_IMAGE },
    { "heif",   MCODE_FICON_IMAGE },
    { "psd",    MCODE_FICON_IMAGE },
    { "ai",     MCODE_FICON_IMAGE },
    { "sketch", MCODE_FICON_IMAGE },
    { "mp4",    MCODE_FICON_VIDEO },
    { "mov",    MCODE_FICON_VIDEO },
    { "webm",   MCODE_FICON_VIDEO },
    { "mkv",    MCODE_FICON_VIDEO },
    { "avi",    MCODE_FICON_VIDEO },
    { "m4v",    MCODE_FICON_VIDEO },
    { "flv",    MCODE_FICON_VIDEO },
    { "wmv",    MCODE_FICON_VIDEO },
    { "mp3",    MCODE_FICON_AUDIO },
    { "wav",    MCODE_FICON_AUDIO },
    { "ogg",    MCODE_FICON_AUDIO },
    { "flac",   MCODE_FICON_AUDIO },
    { "m4a",    MCODE_FICON_AUDIO },
    { "aac",    MCODE_FICON_AUDIO },
    { "opus",   MCODE_FICON_AUDIO },
    { "wma",    MCODE_FICON_AUDIO },
    { "mid",    MCODE_FICON_AUDIO },
    { "midi",   MCODE_FICON_AUDIO },
    { "ttf",    MCODE_FICON_FONT },
    { "otf",    MCODE_FICON_FONT },
    { "woff",   MCODE_FICON_FONT },
    { "woff2",  MCODE_FICON_FONT },
    { "eot",    MCODE_FICON_FONT },

    /* Archives, Packages, Binaries & Shaders/Low-level */
    { "zip",   MCODE_FICON_ZIP },
    { "tar",   MCODE_FICON_ZIP },
    { "gz",    MCODE_FICON_ZIP },
    { "tgz",   MCODE_FICON_ZIP },
    { "bz2",   MCODE_FICON_ZIP },
    { "xz",    MCODE_FICON_ZIP },
    { "7z",    MCODE_FICON_ZIP },
    { "rar",   MCODE_FICON_ZIP },
    { "zst",   MCODE_FICON_ZIP },
    { "dmg",   MCODE_FICON_ZIP },
    { "iso",   MCODE_FICON_ZIP },
    { "a",     MCODE_FICON_LIB },
    { "o",     MCODE_FICON_LIB },
    { "obj",   MCODE_FICON_LIB },
    { "so",    MCODE_FICON_LIB },
    { "dylib", MCODE_FICON_LIB },
    { "dll",   MCODE_FICON_LIB },
    { "lib",   MCODE_FICON_LIB },
    { "jar",   MCODE_FICON_LIB },
    { "war",   MCODE_FICON_LIB },
    { "class", MCODE_FICON_LIB },
    { "pyc",   MCODE_FICON_LIB },
    { "whl",   MCODE_FICON_LIB },
    { "apk",   MCODE_FICON_ANDROID },
    { "aab",   MCODE_FICON_ANDROID },
    { "dex",   MCODE_FICON_ANDROID },
    { "smali", MCODE_FICON_ANDROID },
    { "exe",   MCODE_FICON_EXE },
    { "msi",   MCODE_FICON_EXE },
    { "bin",   MCODE_FICON_EXE },
    { "ipa",   MCODE_FICON_EXE },
    { "deb",   MCODE_FICON_EXE },
    { "rpm",   MCODE_FICON_EXE },
    { "pkg",   MCODE_FICON_EXE },
    { "asm",   MCODE_FICON_ASSEMBLY },
    { "s",     MCODE_FICON_ASSEMBLY },
    { "glsl",  MCODE_FICON_SHADER },
    { "vert",  MCODE_FICON_SHADER },
    { "frag",  MCODE_FICON_SHADER },
    { "comp",  MCODE_FICON_SHADER },
    { "geom",  MCODE_FICON_SHADER },
    { "wgsl",  MCODE_FICON_SHADER },
    { "hlsl",  MCODE_FICON_SHADER },
    { "metal", MCODE_FICON_SHADER },
    { "spv",   MCODE_FICON_SHADER },
    { "wasm",  MCODE_FICON_WEBASSEMBLY },
};

static mcode_file_icon_id apply_light_variant(mcode_file_icon_id id, bool dark) {
    if (dark) return id;
    switch (id) {
    case MCODE_FICON_TOML:      return MCODE_FICON_TOML_LIGHT;
    case MCODE_FICON_JINJA:     return MCODE_FICON_JINJA_LIGHT;
    case MCODE_FICON_PNPM:      return MCODE_FICON_PNPM_LIGHT;
    case MCODE_FICON_BUN:       return MCODE_FICON_BUN_LIGHT;
    case MCODE_FICON_NEXT:      return MCODE_FICON_NEXT_LIGHT;
    case MCODE_FICON_HCL:       return MCODE_FICON_HCL_LIGHT;
    case MCODE_FICON_COPILOT:   return MCODE_FICON_COPILOT_LIGHT;
    case MCODE_FICON_CURSOR:    return MCODE_FICON_CURSOR_LIGHT;
    case MCODE_FICON_REMIX:     return MCODE_FICON_REMIX_LIGHT;
    case MCODE_FICON_TURBOREPO: return MCODE_FICON_TURBOREPO_LIGHT;
    case MCODE_FICON_DENO:      return MCODE_FICON_DENO_LIGHT;
    case MCODE_FICON_VERCEL:    return MCODE_FICON_VERCEL_LIGHT;
    case MCODE_FICON_NETLIFY:   return MCODE_FICON_NETLIFY_LIGHT;
    case MCODE_FICON_OPENAPI:   return MCODE_FICON_OPENAPI_LIGHT;
    default:                    return id;
    }
}

static mcode_file_icon_id resolve_file_icon_id(const char *filename, bool dark) {
    const char *base = path_basename(filename);
    mcode_file_icon_id id = MCODE_FICON_DOCUMENT;

    /* Special filenames, prefixes, and compound suffixes (checked before extension). */
    if (str_eq_ci(base, "CLAUDE.md") || str_eq_ci(base, "CLAUDE.local.md")) {
        id = MCODE_FICON_CLAUDE;
    } else if (str_eq_ci(base, "GEMINI.md")) {
        id = MCODE_FICON_GEMINI;
    } else if (str_eq_ci(base, "copilot-instructions.md")) {
        id = MCODE_FICON_COPILOT;
    } else if (str_eq_ci(base, ".cursorrules") || str_eq_ci(base, ".cursorignore") ||
               str_eq_ci(base, ".cursorindexingignore")) {
        id = MCODE_FICON_CURSOR;
    } else if (str_eq_ci(base, "poetry.lock") || str_eq_ci(base, "poetry.toml")) {
        id = MCODE_FICON_POETRY;
    } else if (str_eq_ci(base, "uv.lock") || str_eq_ci(base, "uv.toml")) {
        id = MCODE_FICON_UV;
    } else if (str_eq_ci(base, "ruff.toml") || str_eq_ci(base, ".ruff.toml")) {
        id = MCODE_FICON_RUFF;
    } else if (str_eq_ci(base, "deno.json") || str_eq_ci(base, "deno.jsonc") ||
               str_eq_ci(base, "deno.lock")) {
        id = MCODE_FICON_DENO;
    } else if (str_eq_ci(base, "package-lock.json") || str_eq_ci(base, "pnpm-lock.yaml") ||
               str_eq_ci(base, "bun.lockb") || str_eq_ci(base, "go.sum") ||
               str_eq_ci(base, "Package.resolved") || str_eq_ci(base, "gradle.lockfile")) {
        id = MCODE_FICON_LOCK;
    } else if (str_eq_ci(base, "package.json") || str_eq_ci(base, ".nvmrc") ||
               str_eq_ci(base, ".node-version")) {
        id = MCODE_FICON_NODEJS;
    } else if (str_eq_ci(base, ".npmrc") || str_eq_ci(base, ".npmignore")) {
        id = MCODE_FICON_NPM;
    } else if (str_eq_ci(base, ".yarnrc") || str_eq_ci(base, ".yarnrc.yml")) {
        id = MCODE_FICON_YARN;
    } else if (str_eq_ci(base, "pnpm-workspace.yaml") || str_eq_ci(base, ".pnpmfile.cjs")) {
        id = MCODE_FICON_PNPM;
    } else if (str_eq_ci(base, "bunfig.toml")) {
        id = MCODE_FICON_BUN;
    } else if (str_starts_ci(base, ".eslintrc") || str_starts_ci(base, "eslint.config.")) {
        id = MCODE_FICON_ESLINT;
    } else if (str_starts_ci(base, ".prettierrc") || str_starts_ci(base, "prettier.config.") ||
               str_eq_ci(base, ".prettierignore")) {
        id = MCODE_FICON_PRETTIER;
    } else if (str_starts_ci(base, "vite.config.")) {
        id = MCODE_FICON_VITE;
    } else if (str_starts_ci(base, "webpack.config.")) {
        id = MCODE_FICON_WEBPACK;
    } else if (str_starts_ci(base, "tailwind.config.")) {
        id = MCODE_FICON_TAILWINDCSS;
    } else if (str_starts_ci(base, "next.config.")) {
        id = MCODE_FICON_NEXT;
    } else if (str_starts_ci(base, "nuxt.config.") || str_eq_ci(base, ".nuxtignore")) {
        id = MCODE_FICON_NUXT;
    } else if (str_starts_ci(base, "remix.config.")) {
        id = MCODE_FICON_REMIX;
    } else if (str_eq_ci(base, "angular.json") || str_eq_ci(base, ".angular-cli.json")) {
        id = MCODE_FICON_ANGULAR;
    } else if (str_eq_ci(base, ".babelrc") || str_starts_ci(base, ".babelrc.") ||
               str_starts_ci(base, "babel.config.")) {
        id = MCODE_FICON_BABEL;
    } else if (str_starts_ci(base, "rollup.config.")) {
        id = MCODE_FICON_ROLLUP;
    } else if (str_eq_ci(base, "turbo.json")) {
        id = MCODE_FICON_TURBOREPO;
    } else if (str_eq_ci(base, "nx.json")) {
        id = MCODE_FICON_NX;
    } else if (str_starts_ci(base, "postcss.config.") || str_starts_ci(base, ".postcssrc")) {
        id = MCODE_FICON_POSTCSS;
    } else if (str_eq_ci(base, "biome.json") || str_eq_ci(base, "biome.jsonc")) {
        id = MCODE_FICON_BIOME;
    } else if (str_starts_ci(base, ".huskyrc")) {
        id = MCODE_FICON_HUSKY;
    } else if (str_starts_ci(base, ".commitlintrc") || str_starts_ci(base, "commitlint.config.")) {
        id = MCODE_FICON_COMMITLINT;
    } else if (str_eq_ci(base, "tauri.conf.json") ||
               (str_starts_ci(base, "tauri.") && str_ends_ci(base, ".conf.json"))) {
        id = MCODE_FICON_TAURI;
    } else if (str_starts_ci(base, "jest.config.") || str_starts_ci(base, "jest.setup.")) {
        id = MCODE_FICON_JEST;
    } else if (str_starts_ci(base, "vitest.config.")) {
        id = MCODE_FICON_VITEST;
    } else if (str_starts_ci(base, "cypress.config.") || str_eq_ci(base, "cypress.json")) {
        id = MCODE_FICON_CYPRESS;
    } else if (str_starts_ci(base, "playwright.config.")) {
        id = MCODE_FICON_PLAYWRIGHT;
    } else if (str_starts_ci(base, "drizzle.config.")) {
        id = MCODE_FICON_DRIZZLE;
    } else if (str_eq_ci(base, "tsconfig.json") || str_eq_ci(base, "jsconfig.json") ||
               (str_starts_ci(base, "tsconfig.") && str_ends_ci(base, ".json"))) {
        id = MCODE_FICON_TSCONFIG;
    } else if (str_eq_ci(base, "vercel.json") || str_eq_ci(base, ".vercelignore")) {
        id = MCODE_FICON_VERCEL;
    } else if (str_eq_ci(base, "netlify.toml") || str_eq_ci(base, "_redirects") ||
               str_eq_ci(base, "_headers")) {
        id = MCODE_FICON_NETLIFY;
    } else if (str_eq_ci(base, "firebase.json") || str_eq_ci(base, ".firebaserc") ||
               str_eq_ci(base, "firestore.rules") || str_eq_ci(base, "firestore.indexes.json")) {
        id = MCODE_FICON_FIREBASE;
    } else if (str_eq_ci(base, "wrangler.toml") || str_eq_ci(base, "wrangler.json") ||
               str_eq_ci(base, "wrangler.jsonc")) {
        id = MCODE_FICON_CLOUDFLARE;
    } else if (str_eq_ci(base, "kustomization.yaml") || str_eq_ci(base, "kustomization.yml") ||
               str_eq_ci(base, "kubeconfig")) {
        id = MCODE_FICON_KUBERNETES;
    } else if (str_eq_ci(base, "Chart.yaml") || str_eq_ci(base, "Chart.lock") ||
               str_eq_ci(base, "values.yaml") || str_eq_ci(base, ".helmignore")) {
        id = MCODE_FICON_HELM;
    } else if (str_eq_ci(base, "Vagrantfile")) {
        id = MCODE_FICON_VAGRANT;
    } else if (str_eq_ci(base, ".gitlab-ci.yml")) {
        id = MCODE_FICON_GITLAB;
    } else if (str_eq_ci(base, "Jenkinsfile") || str_starts_ci(base, "Jenkinsfile.")) {
        id = MCODE_FICON_JENKINS;
    } else if (str_eq_ci(base, "dependabot.yml") || str_eq_ci(base, "dependabot.yaml")) {
        id = MCODE_FICON_DEPENDABOT;
    } else if (str_eq_ci(base, "renovate.json") || str_eq_ci(base, "renovate.json5") ||
               str_starts_ci(base, ".renovaterc")) {
        id = MCODE_FICON_RENOVATE;
    } else if (str_eq_ci(base, "phpunit.xml") || str_eq_ci(base, "phpunit.xml.dist")) {
        id = MCODE_FICON_PHPUNIT;
    } else if (str_eq_ci(base, "phpstan.neon") || str_eq_ci(base, "phpstan.neon.dist")) {
        id = MCODE_FICON_PHPSTAN;
    } else if (str_eq_ci(base, ".php-cs-fixer.php") || str_eq_ci(base, ".php-cs-fixer.dist.php")) {
        id = MCODE_FICON_PHP_CS_FIXER;
    } else if (str_eq_ci(base, "pom.xml") || str_eq_ci(base, "mvnw") || str_eq_ci(base, "mvnw.cmd")) {
        id = MCODE_FICON_MAVEN;
    } else if (str_eq_ci(base, "AndroidManifest.xml")) {
        id = MCODE_FICON_ANDROID;
    } else if (str_eq_ci(base, "Fastfile") || str_eq_ci(base, "Appfile") ||
               str_eq_ci(base, "Deliverfile") || str_eq_ci(base, "Gymfile") ||
               str_eq_ci(base, "Matchfile") || str_eq_ci(base, "Scanfile")) {
        id = MCODE_FICON_FASTLANE;
    } else if (str_eq_ci(base, "Justfile") || str_eq_ci(base, ".justfile")) {
        id = MCODE_FICON_JUST;
    } else if (str_eq_ci(base, "Taskfile.yml") || str_eq_ci(base, "Taskfile.yaml") ||
               str_eq_ci(base, "Taskfile.dist.yml")) {
        id = MCODE_FICON_TASKFILE;
    } else if (str_eq_ci(base, "project.godot")) {
        id = MCODE_FICON_GODOT;
    } else if (str_eq_ci(base, "swagger.json") || str_eq_ci(base, "swagger.yaml") ||
               str_eq_ci(base, "swagger.yml")) {
        id = MCODE_FICON_SWAGGER;
    } else if (str_eq_ci(base, "openapi.json") || str_eq_ci(base, "openapi.yaml") ||
               str_eq_ci(base, "openapi.yml")) {
        id = MCODE_FICON_OPENAPI;
    } else if (str_eq_ci(base, "favicon.ico") || str_eq_ci(base, "favicon.png") ||
               str_eq_ci(base, "favicon.svg")) {
        id = MCODE_FICON_FAVICON;
    } else if (str_eq_ci(base, ".vimrc") || str_eq_ci(base, ".gvimrc") || str_eq_ci(base, ".exrc")) {
        id = MCODE_FICON_VIM;
    } else if (str_eq_ci(base, ".vscodeignore")) {
        id = MCODE_FICON_VSCODE;
    } else if (str_eq_ci(base, ".editorconfig")) {
        id = MCODE_FICON_EDITORCONFIG;
    } else if (str_eq_ci(base, ".gitignore") || str_eq_ci(base, ".gitattributes") ||
               str_eq_ci(base, ".gitmodules") || str_eq_ci(base, ".gitkeep") ||
               str_eq_ci(base, ".gitconfig") || str_eq_ci(base, ".mailmap")) {
        id = MCODE_FICON_GIT;
    } else if (str_eq_ci(base, ".env") || str_starts_ci(base, ".env.")) {
        id = MCODE_FICON_TUNE;
    } else if (str_eq_ci(base, "Dockerfile") || str_starts_ci(base, "Dockerfile.") ||
               str_eq_ci(base, "Containerfile") || str_starts_ci(base, "Containerfile.") ||
               str_eq_ci(base, ".dockerignore") || str_starts_ci(base, "docker-compose") ||
               str_eq_ci(base, "compose.yml") || str_eq_ci(base, "compose.yaml")) {
        id = MCODE_FICON_DOCKER;
    } else if (str_eq_ci(base, "CMakeLists.txt")) {
        id = MCODE_FICON_CMAKE;
    } else if (str_eq_ci(base, "Makefile") || str_eq_ci(base, "GNUmakefile") ||
               str_eq_ci(base, "Procfile")) {
        id = MCODE_FICON_MAKEFILE;
    } else if (str_eq_ci(base, "BUILD") || str_eq_ci(base, "BUILD.bazel") ||
               str_eq_ci(base, "WORKSPACE") || str_eq_ci(base, "WORKSPACE.bazel")) {
        id = MCODE_FICON_BAZEL;
    } else if (str_eq_ci(base, "meson.build") || str_eq_ci(base, "meson_options.txt")) {
        id = MCODE_FICON_MESON;
    } else if (str_eq_ci(base, "go.mod")) {
        id = MCODE_FICON_GO_MOD;
    } else if (str_eq_ci(base, "gradlew") || str_eq_ci(base, "gradlew.bat")) {
        id = MCODE_FICON_GRADLE;
    } else if (str_eq_ci(base, "nginx.conf")) {
        id = MCODE_FICON_NGINX;
    } else if (str_eq_ci(base, "Gemfile")) {
        id = MCODE_FICON_GEMFILE;
    } else if (str_eq_ci(base, "Rakefile") || str_eq_ci(base, "Podfile") ||
               str_eq_ci(base, "Brewfile")) {
        id = MCODE_FICON_RUBY;
    } else if (str_eq_ci(base, "README") || str_starts_ci(base, "README.")) {
        id = MCODE_FICON_README;
    } else if (str_eq_ci(base, "CHANGELOG") || str_starts_ci(base, "CHANGELOG.") ||
               str_eq_ci(base, "CHANGES.md") || str_eq_ci(base, "HISTORY.md")) {
        id = MCODE_FICON_CHANGELOG;
    } else if (str_eq_ci(base, "CONTRIBUTING") || str_starts_ci(base, "CONTRIBUTING.")) {
        id = MCODE_FICON_CONTRIBUTING;
    } else if (str_eq_ci(base, "TODO") || str_starts_ci(base, "TODO.")) {
        id = MCODE_FICON_TODO;
    } else if (str_eq_ci(base, "CODEOWNERS")) {
        id = MCODE_FICON_CODEOWNERS;
    } else if (str_eq_ci(base, "LICENSE") || str_starts_ci(base, "LICENSE.") ||
               str_eq_ci(base, "LICENCE") || str_starts_ci(base, "LICENCE.") ||
               str_eq_ci(base, "COPYING") || str_starts_ci(base, "COPYING.")) {
        id = MCODE_FICON_LICENSE;
    } else if (str_eq_ci(base, ".bashrc") || str_eq_ci(base, ".bash_profile") ||
               str_eq_ci(base, ".bash_logout") || str_eq_ci(base, ".zshrc") ||
               str_eq_ci(base, ".zprofile") || str_eq_ci(base, ".zshenv") ||
               str_eq_ci(base, ".profile")) {
        id = MCODE_FICON_CONSOLE;
    } else if (str_ends_ci(base, ".stories.js") || str_ends_ci(base, ".stories.jsx") ||
               str_ends_ci(base, ".stories.ts") || str_ends_ci(base, ".stories.tsx") ||
               str_ends_ci(base, ".stories.mdx")) {
        id = MCODE_FICON_STORYBOOK;
    } else if (str_ends_ci(base, ".test.jsx") || str_ends_ci(base, ".spec.jsx") ||
               str_ends_ci(base, ".test.tsx") || str_ends_ci(base, ".spec.tsx")) {
        id = MCODE_FICON_TEST_JSX;
    } else if (str_ends_ci(base, ".test.ts") || str_ends_ci(base, ".spec.ts") ||
               str_ends_ci(base, ".test.mts") || str_ends_ci(base, ".spec.mts") ||
               str_ends_ci(base, ".test.cts") || str_ends_ci(base, ".spec.cts")) {
        id = MCODE_FICON_TEST_TS;
    } else if (str_ends_ci(base, ".test.js") || str_ends_ci(base, ".spec.js") ||
               str_ends_ci(base, ".test.mjs") || str_ends_ci(base, ".spec.mjs") ||
               str_ends_ci(base, ".test.cjs") || str_ends_ci(base, ".spec.cjs")) {
        id = MCODE_FICON_TEST_JS;
    } else if (str_ends_ci(base, ".blade.php")) {
        id = MCODE_FICON_LARAVEL;
    } else if (str_ends_ci(base, ".d.ts") || str_ends_ci(base, ".d.mts") ||
               str_ends_ci(base, ".d.cts")) {
        id = MCODE_FICON_TYPESCRIPT_DEF;
    } else {
        const char *dot = strrchr(base, '.');
        const char *ext = (dot && dot > base && dot[1]) ? dot + 1 : NULL;
        bool matched = false;
        if (ext) {
            int c0 = tolower((unsigned char)ext[0]);
            for (size_t i = 0; i < sizeof(k_file_ext_rules) / sizeof(k_file_ext_rules[0]); ++i) {
                const file_ext_icon_rule *r = &k_file_ext_rules[i];
                if ((unsigned char)r->ext[0] == (unsigned char)c0 && str_eq_ci(ext, r->ext)) {
                    id = r->icon;
                    matched = true;
                    break;
                }
            }
        }
        if (!matched && base[0] == '.') {
            id = MCODE_FICON_SETTINGS;
        }
    }

    return apply_light_variant(id, dark);
}

const char *mcode_ui_resolve_file_icon_name(const char *filename, bool dark) {
    mcode_file_icon_id id = resolve_file_icon_id(filename, dark);
    return k_mcode_file_icon_spans[id].name;
}

static cui_ctx *s_file_icon_ui = NULL;
static cui_texture s_file_icon_tex[MCODE_FICON_COUNT];
static bool s_file_icon_tried[MCODE_FICON_COUNT];

void mcode_ui_file_icons_reset(void) {
    s_file_icon_ui = NULL;
    memset(s_file_icon_tex, 0, sizeof s_file_icon_tex);
    memset(s_file_icon_tried, 0, sizeof s_file_icon_tried);
}

static cui_texture ensure_file_icon_texture(cui_ctx *ui, mcode_file_icon_id id) {
    if (!ui || id < 0 || id >= MCODE_FICON_COUNT) return 0;
    if (s_file_icon_ui != ui) {
        mcode_ui_file_icons_reset();
        s_file_icon_ui = ui;
    }
    if (!s_file_icon_tried[id]) {
        s_file_icon_tried[id] = true;
        const mcode_file_icon_span *sp = &k_mcode_file_icon_spans[id];
        int w = 0, h = 0;
        unsigned char *px = cui__png_decode(k_mcode_file_icons_png + sp->offset,
                                            (int)sp->size, &w, &h);
        if (px) {
            if (w > 0 && h > 0) {
                s_file_icon_tex[id] = cui_image_create(ui, w, h, px);
            }
            cui__png_free(px);
        }
    }
    return s_file_icon_tex[id];
}

/* Material Icon Theme file icon rendered from embedded 32x32 RGBA PNGs. */
void mcode_ui_draw_file_type_icon(cui_ctx *ui, const char *filename, bool muted) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    mcode_file_icon_id id = resolve_file_icon_id(filename, dark);
    cui_texture tex = ensure_file_icon_texture(ui, id);
    cui_color tint = muted ? cui_alpha(CUI_RGBA(0xffffffffu), dark ? 0.55f : 0.60f)
                           : CUI_RGBA(0xffffffffu);

    cui_box(ui, .width = CUI_PX(16), .height = CUI_PX(16),
            .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
        if (tex) {
            cui_image(ui, tex, .width = CUI_PX(15), .height = CUI_PX(15), .tint = tint);
        } else {
            cui_color fb = cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY);
            if (muted) fb = cui_alpha(fb, dark ? 0.55f : 0.60f);
            cui_icon(ui, CUI_ICON_FILE, 13.5f, fb);
        }
    }
}

static cui_color folder_icon_color(cui_ctx *ui, const char *name, bool git_ignored) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color col;
    if (strcmp(name, "build") == 0 || strcmp(name, "dist") == 0 || strcmp(name, "out") == 0) {
        col = dark ? CUI_RGBA(0xe8a8a8ffu) : CUI_RGBA(0xb45353ffu);
    } else if (strcmp(name, "src") == 0) {
        col = dark ? CUI_RGBA(0x60a5faffu) : CUI_RGBA(0x2563ebffu);
    } else if (strcmp(name, "tests") == 0 || strcmp(name, "Testing") == 0 || strcmp(name, "test") == 0) {
        col = dark ? CUI_RGBA(0x34d399ffu) : CUI_RGBA(0x059669ffu);
    } else if (strcmp(name, "generated") == 0) {
        col = dark ? CUI_RGBA(0xf87171ffu) : CUI_RGBA(0xdc2626ffu);
    } else if (strcmp(name, "resources") == 0 || strcmp(name, "assets") == 0) {
        col = dark ? CUI_RGBA(0xfbbf24ffu) : CUI_RGBA(0xd97706ffu);
    } else if (strcmp(name, "scripts") == 0) {
        col = dark ? CUI_RGBA(0xa78bfaffu) : CUI_RGBA(0x7c3aedffu);
    } else {
        col = dark ? CUI_RGBA(0x8e99a8ffu) : CUI_RGBA(0x64748bffu);
    }
    if (git_ignored) {
        col = cui_alpha(col, dark ? 0.60f : 0.58f);
    }
    return col;
}

static void count_git_groups(const mcode_app *app, int *out_staged, int *out_unstaged) {
    int staged = 0, unstaged = 0;
    if (app) {
        for (int i = 0; i < app->git_file_count; ++i) {
            if (app->git_files[i].staged) ++staged;
            else ++unstaged;
        }
    }
    if (out_staged) *out_staged = staged;
    if (out_unstaged) *out_unstaged = unstaged;
}

static bool draw_commit_menu_item(cui_ctx *ui, const char *id, const char *icon,
                                  const char *label, bool disabled) {
    cui_id cid = cui_make_id(ui, id);
    bool hov = !disabled && rect_contains(cui_get_rect(ui, cid), cui_mouse_pos(ui));
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    cui_color bg = hov ? cui_alpha(fg, 0.08f) : CUI_RGBA(0x00000001u);
    cui_color txt = disabled ? CUI_COLOR_TEXT_MUTED : CUI_COLOR_FOREGROUND;
    cui_color ic = disabled ? CUI_COLOR_TEXT_MUTED : CUI_COLOR_TEXT_SECONDARY;

    bool clicked = cui_card_begin(ui, &(cui_card_opts){
        .id = id,
        .dir = CUI_ROW,
        .align = CUI_ALIGN_CENTER,
        .width = CUI_FILL,
        .pad_x = 9,
        .pad_y = 6,
        .gap = 8,
        .hoverable = !disabled,
        .border = -1.0f,
        .radius = 6.0f,
        .bg = bg,
    });
    if (icon && icon[0]) {
        cui_icon(ui, icon, 14.0f, ic);
    }
    cui_text(ui, label, .size = 13.5f, .color = txt, .width = CUI_FILL, .nowrap = true);
    cui_card_end(ui);
    return clicked && !disabled;
}

static float context_menu_width(void) {
#if defined(__APPLE__) || defined(_WIN32)
    return 184.0f;
#else
    return 196.0f;
#endif
}

static float context_menu_row_height(cui_ctx *ui) {
    float scale = (ui && cui_theme_get(ui)->font_scale > 0.0f)
        ? cui_theme_get(ui)->font_scale : 1.0f;
    return (float)(int)(13.0f * scale * 1.45f + 0.5f) + 10.0f;
}

static bool draw_context_menu_item_ex(cui_ctx *ui, const char *id, const char *icon,
                                      const char *label, bool disabled, bool danger) {
    cui_id cid = cui_make_id(ui, id);
    bool hov = !disabled && rect_contains(cui_get_rect(ui, cid), cui_mouse_pos(ui));
    cui_color accent = cui_color_of(ui, danger ? CUI_COLOR_DANGER : CUI_COLOR_FOREGROUND);
    cui_color bg = hov ? cui_alpha(accent, danger ? 0.10f : 0.08f) : CUI_RGBA(0x00000001u);
    cui_color txt = disabled ? CUI_COLOR_TEXT_MUTED
                             : (danger ? CUI_COLOR_DANGER : CUI_COLOR_FOREGROUND);
    cui_color ic = disabled ? CUI_COLOR_TEXT_MUTED
                            : (danger ? CUI_COLOR_DANGER : CUI_COLOR_TEXT_SECONDARY);

    bool clicked = cui_card_begin(ui, &(cui_card_opts){
        .id = id,
        .dir = CUI_ROW,
        .align = CUI_ALIGN_CENTER,
        .width = CUI_FILL,
        .height = CUI_PX(context_menu_row_height(ui)),
        .pad_x = 8,
        .pad_y = 0,
        .gap = 7,
        .hoverable = !disabled,
        .border = -1.0f,
        .radius = 5.0f,
        .bg = bg,
    });
    if (icon && icon[0]) {
        cui_icon(ui, icon, 14.0f, ic);
    }
    cui_text(ui, label, .size = 13.0f, .color = txt, .width = CUI_FILL, .nowrap = true);
    cui_card_end(ui);
    return clicked && !disabled;
}

static bool draw_context_menu_item(cui_ctx *ui, const char *id, const char *icon,
                                   const char *label, bool disabled) {
    return draw_context_menu_item_ex(ui, id, icon, label, disabled, false);
}

static void draw_context_menu_sep(cui_ctx *ui) {
    cui_box(ui, .width = CUI_FILL, .height = CUI_PX(5.0f),
            .pad_x = 4, .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
        cui_separator(ui);
    }
}

static void reveal_in_file_manager(mcode_app *app, cui_ctx *ui, const char *full_path) {
    if (!full_path || !full_path[0]) return;
    if (!app_reveal_in_file_manager(full_path) && ui) {
        app_chrome_notify(app->chrome, ui, "Could not show item in file manager.", CUI_TONE_DANGER);
    }
}

static void open_file_context_menu(mcode_app *app, cui_ctx *ui, mcode_file_ctx_kind kind,
                                   int index, bool is_dir, bool is_expanded,
                                   bool is_staged, bool is_deleted,
                                   bool is_untracked, bool is_conflicted,
                                   const char *workdir, const char *rel_path) {
    if (!app || !ui) return;
    cui_vec2 mp = cui_mouse_pos(ui);
    app->file_ctx_open = true;
    app->file_ctx_opened_this_frame = true;
    app->file_ctx_swallow_left = false;
    app->file_ctx_avoid_toast = app_chrome_has_active_toast(app->chrome, ui);
    app->file_ctx_kind = kind;
    app->file_ctx_x = mp.x;
    app->file_ctx_y = mp.y;
    app->file_ctx_index = index;
    app->file_ctx_line = 0;
    app->file_ctx_is_dir = is_dir;
    app->file_ctx_is_image = false;
    app->file_ctx_is_external = false;
    app->file_ctx_is_expanded = is_expanded;
    app->file_ctx_is_staged = is_staged;
    app->file_ctx_is_deleted = is_deleted;
    app->file_ctx_is_untracked = is_untracked;
    app->file_ctx_is_conflicted = is_conflicted;
    snprintf(app->file_ctx_workdir, sizeof app->file_ctx_workdir, "%s",
             workdir ? workdir : "");
    if (workdir && workdir[0] && mcode_remote_ws_is_set(&app->git_remote) &&
        strcmp(app->git_workdir, workdir) == 0) {
        app->file_ctx_remote = app->git_remote;
    } else {
        memset(&app->file_ctx_remote, 0, sizeof app->file_ctx_remote);
    }
    snprintf(app->file_ctx_rel_path, sizeof app->file_ctx_rel_path, "%s",
             rel_path ? rel_path : "");
    app->file_ctx_full_path[0] = '\0';
    app->file_ctx_remote_path[0] = '\0';
    app->file_ctx_label[0] = '\0';
    if ((kind == MCODE_FILE_CTX_TREE || kind == MCODE_FILE_CTX_CHANGE) &&
        !is_dir && !is_deleted && rel_path && rel_path[0]) {
        if (mcode_remote_ws_is_set(&app->file_ctx_remote)) {
            app->file_ctx_is_external = mcode_media_has_external_ext(rel_path);
        } else if (workdir && workdir[0]) {
            app->file_ctx_is_external = !mcode_ui_local_file_can_preview(app, ui, workdir, rel_path);
        }
    }
}

static bool match_rel_prefix(const char *full, const char *root, char *rel_out, size_t rel_cap) {
    size_t rlen = strlen(root);
    if (rlen == 0) return false;
    if (strncmp(full, root, rlen) != 0) return false;
    if (full[rlen] != '/' && full[rlen] != '\\') return false;
    const char *tail = full + rlen + 1;
    if (!tail[0]) return false;
    size_t len = strlen(tail);
    if (len >= rel_cap) return false;
    for (size_t i = 0; i < len; ++i) {
        rel_out[i] = (tail[i] == '\\') ? '/' : tail[i];
    }
    rel_out[len] = '\0';
    if (!mcode_rel_path_is_safe(rel_out)) {
        rel_out[0] = '\0';
        return false;
    }
    return true;
}

static bool extract_rel_under_workdir(const char *full_path, const char *workdir,
                                      char *rel_out, size_t rel_cap) {
    if (rel_out && rel_cap > 0) rel_out[0] = '\0';
    if (!full_path || !full_path[0] || !workdir || !workdir[0] || !rel_out || rel_cap == 0) {
        return false;
    }
    char norm_wd[MCODE_PATH_MAX];
    char norm_full[MCODE_PATH_MAX];
    mcode_normalize_path(norm_wd, sizeof norm_wd, workdir);
    mcode_normalize_path(norm_full, sizeof norm_full, full_path);
    if (match_rel_prefix(norm_full, norm_wd, rel_out, rel_cap)) return true;
#ifndef _WIN32
    char real_wd[PATH_MAX];
    char real_full[PATH_MAX];
    if (realpath(norm_wd, real_wd) && realpath(norm_full, real_full)) {
        mcode_normalize_path(real_wd, sizeof real_wd, real_wd);
        mcode_normalize_path(real_full, sizeof real_full, real_full);
        if (match_rel_prefix(real_full, real_wd, rel_out, rel_cap)) return true;
    }
#endif
    return false;
}

static bool resolve_chat_file_target(mcode_app *app, const char *full_path, const char *workdir,
                                     char *norm_full, size_t norm_full_cap,
                                     char *norm_wd, size_t norm_wd_cap,
                                     char *rel, size_t rel_cap, bool *out_is_dir) {
    if (!app || !full_path || !full_path[0]) return false;

    mcode_normalize_path(norm_full, norm_full_cap, full_path);
#ifdef _WIN32
    struct _stat64 st;
    if (_stat64(norm_full, &st) != 0) return false;
    if (out_is_dir) *out_is_dir = (st.st_mode & _S_IFMT) == _S_IFDIR;
#else
    struct stat st;
    if (stat(norm_full, &st) != 0) return false;
    if (out_is_dir) *out_is_dir = S_ISDIR(st.st_mode);
#endif

    const char *wd = (workdir && workdir[0]) ? workdir : NULL;
    if (!wd) {
        const mcode_thread *t = mcode_store_selected_thread(&app->store);
        if (t && t->workdir[0]) wd = t->workdir;
        else if (app->git_workdir[0]) wd = app->git_workdir;
    }
    norm_wd[0] = '\0';
    rel[0] = '\0';
    if (wd && wd[0]) {
        mcode_normalize_path(norm_wd, norm_wd_cap, wd);
        (void)extract_rel_under_workdir(norm_full, norm_wd, rel, rel_cap);
    }
    return true;
}

static bool split_chat_file_root_rel(const char *full_path, const char *workdir,
                                     const char *rel_path, char *dir_buf, size_t dir_cap,
                                     const char **out_root, const char **out_rel) {
    if (!full_path || !full_path[0] || !dir_buf || dir_cap == 0 || !out_root || !out_rel) {
        return false;
    }
    if (workdir && workdir[0] && rel_path && rel_path[0]) {
        *out_root = workdir;
        *out_rel = rel_path;
        return true;
    }
    const char *slash = strrchr(full_path, '/');
    const char *bslash = strrchr(full_path, '\\');
    const char *sep = (bslash && (!slash || bslash > slash)) ? bslash : slash;
    if (!sep || !sep[1] || !mcode_rel_path_is_safe(sep + 1)) {
        return false;
    }
    if (sep == full_path) {
        snprintf(dir_buf, dir_cap, "/");
    } else if (sep == full_path + 2 && isalpha((unsigned char)full_path[0]) && full_path[1] == ':') {
        snprintf(dir_buf, dir_cap, "%c:/", full_path[0]);
    } else {
        size_t dlen = (size_t)(sep - full_path);
        if (dlen >= dir_cap) dlen = dir_cap - 1;
        memcpy(dir_buf, full_path, dlen);
        dir_buf[dlen] = '\0';
    }
    *out_root = dir_buf;
    *out_rel = sep + 1;
    return true;
}

static mcode_open_file_status open_chat_file_in_editor(mcode_app *app, cui_ctx *ui,
                                                       const char *full_path, const char *workdir,
                                                       const char *rel_path, int line) {
    if (!app || !full_path || !full_path[0]) return MCODE_OPEN_FILE_ERROR;
    char dir[MCODE_PATH_MAX];
    const char *root = NULL;
    const char *rel = NULL;
    if (!split_chat_file_root_rel(full_path, workdir, rel_path, dir, sizeof dir, &root, &rel)) {
        return MCODE_OPEN_FILE_UNPREVIEWABLE;
    }
    return mcode_ui_open_file_at_line(app, ui, root, rel, line);
}

static mcode_open_url_fn s_test_open_url_fn = NULL;
static void *s_test_open_url_user = NULL;

void mcode_ui_set_test_open_url(mcode_open_url_fn fn, void *user) {
    s_test_open_url_fn = fn;
    s_test_open_url_user = user;
}

static bool open_external_url(const char *url) {
    if (s_test_open_url_fn) return s_test_open_url_fn(url, s_test_open_url_user);
    return cui_app_open_url(url);
}

bool mcode_ui_open_chat_file(mcode_app *app, cui_ctx *ui,
                             const char *full_path, const char *workdir, int line) {
    if (!app || !ui || !full_path || !full_path[0]) return false;
    char norm_full[MCODE_PATH_MAX];
    char norm_wd[MCODE_PATH_MAX];
    char rel[512];
    bool is_dir = false;
    if (!resolve_chat_file_target(app, full_path, workdir,
                                  norm_full, sizeof norm_full,
                                  norm_wd, sizeof norm_wd,
                                  rel, sizeof rel, &is_dir)) {
        return false;
    }
    if (is_dir || mcode_media_has_external_ext(norm_full)) {
        if (!open_external_url(norm_full)) {
            app_chrome_notify(app->chrome, ui, "Could not open file externally.", CUI_TONE_WARNING);
        }
        return true;
    }
    if (open_chat_file_in_editor(app, ui, norm_full, rel[0] ? norm_wd : "", rel, line) ==
        MCODE_OPEN_FILE_UNPREVIEWABLE) {
        if (!open_external_url(norm_full)) {
            app_chrome_notify(app->chrome, ui, "Could not open file externally.", CUI_TONE_WARNING);
        }
    }
    return true;
}

bool mcode_ui_open_chat_file_context_menu(mcode_app *app, cui_ctx *ui,
                                          const char *full_path, const char *workdir,
                                          int line, bool is_image, const char *label) {
    if (!app || !ui || !full_path || !full_path[0]) return false;

    char norm_full[MCODE_PATH_MAX];
    char norm_wd[MCODE_PATH_MAX];
    char rel[512];
    bool is_dir = false;
    if (!resolve_chat_file_target(app, full_path, workdir,
                                  norm_full, sizeof norm_full,
                                  norm_wd, sizeof norm_wd,
                                  rel, sizeof rel, &is_dir)) {
        return false;
    }

    open_file_context_menu(app, ui, MCODE_FILE_CTX_CHAT,
                           -1, is_dir, false, false, false, false, false,
                           rel[0] ? norm_wd : "", rel);
    app->file_ctx_is_image = !is_dir && is_image;
    app->file_ctx_is_external = false;
    if (!is_dir && !app->file_ctx_is_image) {
        char dir[MCODE_PATH_MAX];
        const char *root = NULL;
        const char *rpath = NULL;
        if (split_chat_file_root_rel(norm_full, rel[0] ? norm_wd : "", rel,
                                     dir, sizeof dir, &root, &rpath)) {
            app->file_ctx_is_external = !mcode_ui_local_file_can_preview(app, ui, root, rpath);
        } else {
            app->file_ctx_is_external = true;
        }
    }
    app->file_ctx_line = line > 0 ? line : 0;
    snprintf(app->file_ctx_full_path, sizeof app->file_ctx_full_path, "%s", norm_full);
    snprintf(app->file_ctx_label, sizeof app->file_ctx_label, "%s", label ? label : "");
    return true;
}

bool mcode_ui_open_remote_image_context_menu(mcode_app *app, cui_ctx *ui,
                                             const mcode_remote_ws_ref *ws,
                                             const char *remote_path,
                                             const char *cache_path,
                                             const char *label) {
    if (!app || !ui || !ws || !ws->worker_id[0] || !remote_path || !remote_path[0]) return false;
    open_file_context_menu(app, ui, MCODE_FILE_CTX_CHAT, -1, false, false, false, false, false, false, "", "");
    app->file_ctx_is_image = true;
    app->file_ctx_remote = *ws;
    snprintf(app->file_ctx_remote_path, sizeof app->file_ctx_remote_path, "%s", remote_path);
    snprintf(app->file_ctx_full_path, sizeof app->file_ctx_full_path, "%s",
             (cache_path && cache_path[0]) ? cache_path : "");
    snprintf(app->file_ctx_label, sizeof app->file_ctx_label, "%s", label ? label : "");
    return true;
}

static void promote_project_for_workdir(mcode_app *app, const char *workdir) {
    if (!app) return;
    if (workdir && workdir[0]) {
        mcode_project *p = mcode_store_find_project_by_path(&app->store, workdir);
        if (p) {
            char pid[MCODE_ID_MAX];
            snprintf(pid, sizeof pid, "%s", p->id);
            mcode_ui_promote_project(app, pid);
            return;
        }
    }
    mcode_thread *t = mcode_store_selected_thread(&app->store);
    if (t && t->project_id[0]) {
        mcode_ui_promote_project(app, t->project_id);
    } else if (app->store.selected_project_id[0]) {
        mcode_ui_promote_project(app, app->store.selected_project_id);
    }
}

static void format_sync_changes_text(const mcode_git_sync_status *sync, char *out, size_t cap) {
    if (!out || cap == 0) return;
    if (sync && sync->behind > 0 && sync->ahead > 0) {
        snprintf(out, cap, "Sync Changes %d\xe2\x86\x93 %d\xe2\x86\x91", sync->behind, sync->ahead);
    } else if (sync && sync->behind > 0) {
        snprintf(out, cap, "Sync Changes %d\xe2\x86\x93", sync->behind);
    } else if (sync && sync->ahead > 0) {
        snprintf(out, cap, "Sync Changes %d\xe2\x86\x91", sync->ahead);
    } else {
        snprintf(out, cap, "Sync Changes");
    }
}

void mcode_ui_perform_sidebar_commit(mcode_app *app, cui_ctx *ui, const char *workdir,
                                     mcode_post_commit_action post_action) {
    if (!app || !workdir || !workdir[0]) return;
    if (mcode_ui_str_is_blank(app->sidebar_commit_msg)) {
        if (ui) app_chrome_notify(app->chrome, ui, "Enter a commit message first.", CUI_TONE_WARNING);
        app->sidebar_commit_want_focus = true;
        return;
    }

    int staged_count = 0, unstaged_count = 0;
    count_git_groups(app, &staged_count, &unstaged_count);
    if (staged_count == 0 && unstaged_count == 0) {
        mcode_ui_refresh_workspace_git(app);
        if (ui) app_chrome_notify(app->chrome, ui, "No changes to commit.", CUI_TONE_INFO);
        return;
    }

    if (mcode_remote_ws_is_set(&app->git_remote) && strcmp(app->git_workdir, workdir) == 0) {
        if (app->remote_commit_active || app->remote_git_op_active) {
            if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  "A Git operation is already in progress.", CUI_TONE_INFO);
            }
            return;
        }
        const char *followup = (post_action == MCODE_POST_COMMIT_PUSH) ? "push"
                             : (post_action == MCODE_POST_COMMIT_SYNC) ? "sync" : "";
        char req_id[32] = "";
        if (!mcode_ui_remote_ws_is_ready(app, &app->git_remote) ||
            !mcode_remote_git_action(app->remote, &app->git_remote, "commit", NULL,
                                     app->sidebar_commit_msg, followup,
                                     staged_count > 0, false, req_id, sizeof req_id)) {
            if (ui) app_chrome_notify(app->chrome, ui, "Could not commit on remote host.", CUI_TONE_DANGER);
            return;
        }
        app->remote_commit_active = true;
        app->remote_commit_from_dialog = false;
        app->remote_commit_dialog_push = false;
        app->remote_commit_waiting_status = false;
        app->remote_commit_ws = app->git_remote;
        snprintf(app->remote_commit_req, sizeof app->remote_commit_req, "%s", req_id);
        if (ui) cui_request_redraw(ui);
        return;
    }

    (void)mcode_ui_start_local_commit(app, ui, workdir, NULL, app->sidebar_commit_msg,
                                      staged_count > 0, false, post_action);
}

static void draw_diff_line_stats(cui_ctx *ui, const char *id, int added, int removed) {
    char add_buf[24];
    char rem_buf[24];
    snprintf(add_buf, sizeof add_buf, "+%d", added);
    snprintf(rem_buf, sizeof rem_buf, "-%d", removed);
    cui_row(ui, .id = id, .gap = 4, .align = CUI_ALIGN_CENTER) {
        cui_text(ui, add_buf, .font = CUI_FONT_MONO, .size = 12.0f,
                 .color = color_for_git_status_char(ui, 'A'), .tabular = true, .nowrap = true);
        cui_text(ui, rem_buf, .font = CUI_FONT_MONO, .size = 12.0f,
                 .color = color_for_git_status_char(ui, 'D'), .tabular = true, .nowrap = true);
    }
}

static bool always_show_change_counts(const mcode_app *app) {
    return app->chrome && app_chrome_settings(app->chrome)->mcode.always_show_change_counts;
}

static void draw_right_sidebar_top_header(mcode_app *app, cui_ctx *ui) {
    const char *branch = (app->git_sync.valid && app->git_sync.branch[0])
        ? app->git_sync.branch : NULL;
    cui_row(ui, .id = "changes-header", .width = CUI_FILL, .pad_left = 12, .pad_right = 8,
            .pad_top = 6, .pad_bottom = 0, .gap = 2, .align = CUI_ALIGN_CENTER) {
        cui_text(ui, "Changes", .font = CUI_FONT_MEDIUM, .size = 14.0f,
                 .color = CUI_COLOR_FOREGROUND, .nowrap = true);
        if (app->git_file_count > 0 &&
            (app->git_total_added > 0 || app->git_total_removed > 0)) {
            draw_diff_line_stats(ui, "changes-header-stats",
                                 app->git_total_added, app->git_total_removed);
        }
        cui_spacer(ui);

        if (branch) {
            char br_lbl[48];
            char br_tip[192];
            if (strlen(branch) > 10) {
                snprintf(br_lbl, sizeof br_lbl, "%.9s\xe2\x80\xa6###sc-branch-btn", branch);
            } else {
                snprintf(br_lbl, sizeof br_lbl, "%s###sc-branch-btn", branch);
            }
            snprintf(br_tip, sizeof br_tip, "Branch: %s — Switch / Create Branch & Worktrees", branch);
            if (cui_button(ui, br_lbl,
                           .variant = CUI_BUTTON_GHOST,
                           .size = CUI_SIZE_SM,
                           .icon = CUI_ICON_GIT_BRANCH,
                           .tooltip = br_tip)) {
                mcode_ui_open_git_tools(app, ui, 0);
            }
        }
        if (app->git_sync.valid) {
            if (cui_icon_button(ui, CUI_ICON_HISTORY,
                                .variant = CUI_BUTTON_GHOST,
                                .size = CUI_SIZE_SM,
                                .width = CUI_PX(24),
                                .color = CUI_COLOR_TEXT_SECONDARY,
                                .tooltip = "Commit History")) {
                mcode_ui_open_git_tools(app, ui, 2);
            }
        }

        if (cui_icon_button(ui, CUI_ICON_REFRESH_CW,
                            .variant = CUI_BUTTON_GHOST,
                            .size = CUI_SIZE_SM,
                            .width = CUI_PX(24),
                            .color = CUI_COLOR_TEXT_SECONDARY,
                            .tooltip = "Refresh Changes & Files",
                            .shortcut = MCODE_MOD_LABEL " R")) {
            mcode_app_action_refresh_diff(ui, app);
        }
    }
}

int mcode_ui_draw_commit_msg_input(mcode_app *app, cui_ctx *ui, const char *id,
                                   char *buf, size_t cap, const char *placeholder,
                                   cui_control_size size, float font_size,
                                   cui_color bg, cui_color border_color, float radius,
                                   const char *workdir, bool staged_only, bool has_changes,
                                   mcode_commit_gen_target target) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    bool show_auto_push = (target == MCODE_COMMIT_GEN_SIDEBAR);
    bool generating = mcode_ui_is_generating_commit_msg(app, target);
    bool gen_is_auto_push = generating && (app->commit_gen_post_action == MCODE_POST_COMMIT_PUSH);
    bool gen_is_plain = generating && !gen_is_auto_push;
    bool can_generate = has_changes && workdir && workdir[0];
    bool btn_disabled = !gen_is_plain && (!can_generate || gen_is_auto_push);
    bool op_busy = show_auto_push && mcode_ui_is_git_op_running(app, workdir);
    bool no_remote = show_auto_push && app->git_sync.valid && workdir &&
                     strcmp(app->git_workdir, workdir) == 0 && !app->git_sync.has_remote;
    bool can_auto_push = show_auto_push && can_generate && !op_busy && !no_remote;
    bool push_disabled = !gen_is_auto_push && !can_auto_push;
    float btn_sz = (size == CUI_SIZE_SM) ? 24.0f : 26.0f;
    float icon_sz = (size == CUI_SIZE_SM) ? 13.5f : 14.5f;
    float right_inset = (size == CUI_SIZE_SM) ? 4.0f : 5.0f;
    bool hover_blocked = (target == MCODE_COMMIT_GEN_SIDEBAR &&
                          (mcode_ui_any_modal_open(app) || app->file_ctx_open));

    int flags = 0;
    cui_id input_cid = 0;

    cui_push_id(ui, id);
    cui_id gen_id = cui_make_id(ui, "autogen");
    cui_id push_id = cui_make_id(ui, "autogen-push");
    cui_vec2 mp = cui_mouse_pos(ui);
    bool gen_hov = !btn_disabled && !hover_blocked &&
                   rect_contains(cui_get_rect(ui, gen_id), mp);
    bool push_hov = show_auto_push && !push_disabled && !hover_blocked &&
                    rect_contains(cui_get_rect(ui, push_id), mp);

    cui_box(ui, .dir = CUI_STACK, .width = CUI_FILL,
            .align = CUI_ALIGN_END, .justify = CUI_JUSTIFY_CENTER) {
        flags = cui_input(ui, "field", buf, cap,
                          .placeholder = placeholder,
                          .size = size,
                          .font_size = font_size,
                          .width = CUI_FILL,
                          .suffix = show_auto_push ? "            " : "     ",
                          .bg = bg,
                          .border_color = border_color,
                          .radius = radius);
        input_cid = cui_last_id(ui);

        cui_row(ui, .pad_right = right_inset, .gap = 2,
                .align = CUI_ALIGN_CENTER) {
            cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
            cui_color hover_bg = cui_alpha(fg, dark ? 0.12f : 0.08f);
            cui_color icon_col = btn_disabled
                ? cui_alpha(fg, dark ? 0.28f : 0.30f)
                : (gen_hov
                       ? (app_theme_has_accent(ui)
                              ? CUI_COLOR_ACCENT
                              : CUI_COLOR_FOREGROUND)
                       : CUI_COLOR_TEXT_SECONDARY);

            cui_push_disabled(ui, btn_disabled);
            bool clicked = cui_card_begin(ui, &(cui_card_opts){
                .id = "autogen",
                .width = CUI_PX(btn_sz),
                .height = CUI_PX(btn_sz),
                .pad = 1,
                .hoverable = true,
                .border = -1.0f,
                .radius = 4.5f,
                .bg = gen_hov ? hover_bg : CUI_RGBA(0x00000001u),
            });
            cui_box(ui, .width = CUI_FILL, .height = CUI_FILL,
                    .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                if (gen_is_plain) {
                    cui_spinner(ui, icon_sz - 1.5f);
                } else {
                    cui_icon(ui, CUI_ICON_SPARKLES, icon_sz, icon_col);
                }
            }
            cui_card_end(ui);
            cui_pop_disabled(ui);

            cui_tooltip(ui, gen_is_plain
                            ? "Generating commit message... (Click to cancel)"
                            : (gen_is_auto_push
                                   ? "Auto-commit & push in progress..."
                                   : (can_generate
                                          ? "Generate Commit Message"
                                          : "No changes to generate commit message")));

            if (clicked) {
                if (gen_is_plain) {
                    mcode_ui_cancel_commit_msg_gen(app);
                } else if (can_generate && !gen_is_auto_push) {
                    mcode_ui_start_commit_msg_gen(app, ui, workdir, staged_only, target);
                }
            }

            if (show_auto_push) {
                cui_color push_col = push_disabled
                    ? cui_alpha(fg, dark ? 0.28f : 0.30f)
                    : (push_hov
                           ? (app_theme_has_accent(ui)
                                  ? CUI_COLOR_ACCENT
                                  : CUI_COLOR_FOREGROUND)
                           : CUI_COLOR_TEXT_SECONDARY);

                cui_push_disabled(ui, push_disabled);
                bool push_clicked = cui_card_begin(ui, &(cui_card_opts){
                    .id = "autogen-push",
                    .width = CUI_PX(btn_sz),
                    .height = CUI_PX(btn_sz),
                    .pad = 1,
                    .hoverable = true,
                    .border = -1.0f,
                    .radius = 4.5f,
                    .bg = push_hov ? hover_bg : CUI_RGBA(0x00000001u),
                });
                cui_box(ui, .width = CUI_FILL, .height = CUI_FILL,
                        .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                    if (gen_is_auto_push) {
                        cui_spinner(ui, icon_sz - 1.5f);
                    } else {
                        cui_icon(ui, CUI_ICON_UPLOAD, icon_sz, push_col);
                    }
                }
                cui_card_end(ui);
                cui_pop_disabled(ui);

                cui_tooltip(ui, gen_is_auto_push
                                ? "Generating commit message to push... (Click to cancel)"
                                : (op_busy
                                       ? "Git operation in progress"
                                       : (!can_generate
                                              ? "No changes to commit & push"
                                              : (no_remote
                                                     ? "No Git remote configured"
                                                     : "Generate Commit Message, Commit & Push"))));

                if (push_clicked) {
                    if (gen_is_auto_push) {
                        mcode_ui_cancel_commit_msg_gen(app);
                    } else if (gen_is_plain && can_auto_push &&
                               strcmp(app->commit_gen_workdir, workdir) == 0) {
                        app->commit_gen_post_action = MCODE_POST_COMMIT_PUSH;
                        cui_request_redraw(ui);
                    } else if (can_auto_push) {
                        (void)mcode_ui_start_commit_msg_gen_ex(app, ui, workdir, staged_only,
                                                               target, MCODE_POST_COMMIT_PUSH);
                    }
                }
            }
        }
    }

    if (target == MCODE_COMMIT_GEN_SIDEBAR && app->sidebar_commit_want_focus && input_cid != 0) {
        cui_set_focus(ui, input_cid);
        app->sidebar_commit_want_focus = false;
    } else if (app->commit_gen_focus_target == target && input_cid != 0) {
        if (!cui_wants_keyboard(ui)) {
            cui_set_focus(ui, input_cid);
        }
        app->commit_gen_focus_target = MCODE_COMMIT_GEN_NONE;
    }

    cui_pop_id(ui);
    return flags;
}

typedef enum {
    SC_BTN_COMMIT = 0,
    SC_BTN_SYNC,
    SC_BTN_PUBLISH,
    SC_BTN_BUSY,
} sc_primary_btn_mode;

static void draw_source_control_commit_box(mcode_app *app, cui_ctx *ui,
                                           mcode_thread *thread, mcode_project *proj,
                                           const char *workdir) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    const mcode_git_sync_status *sync =
        (app->git_sync.valid && strcmp(app->git_workdir, workdir) == 0)
            ? &app->git_sync : NULL;
    const char *branch = (sync && sync->branch[0]) ? sync->branch
                       : (thread && thread->branch[0]) ? thread->branch
                       : (proj && proj->default_branch[0]) ? proj->default_branch
                       : "HEAD";
    int staged_count = 0, unstaged_count = 0;
    count_git_groups(app, &staged_count, &unstaged_count);
    int change_count = app->git_file_count;
    bool has_changes = (change_count > 0);
    bool commit_busy = mcode_ui_is_remote_commit_running(app, workdir) ||
                       (mcode_ui_active_git_op_kind(app, workdir) == MCODE_GIT_OP_COMMIT);
    bool op_busy = mcode_ui_is_git_op_running(app, workdir);
    bool can_sync = (sync != NULL && sync->has_upstream && (sync->ahead > 0 || sync->behind > 0));
    bool can_publish = (sync != NULL && !sync->has_upstream && !sync->is_unborn &&
                        !sync->is_detached && sync->has_remote);
    bool can_push_remote = (sync != NULL && sync->has_remote && !sync->is_unborn);
    bool can_pull_remote = (sync != NULL && sync->has_upstream);

    static char placeholder[160];
#ifdef __APPLE__
    snprintf(placeholder, sizeof placeholder, "Message (Cmd+Enter to commit on \"%s\")", branch);
#else
    snprintf(placeholder, sizeof placeholder, "Message (Ctrl+Enter to commit on \"%s\")", branch);
#endif

    cui_column(ui, .width = CUI_FILL, .pad_left = 10, .pad_right = 10,
               .pad_top = 2, .pad_bottom = 6, .gap = 7) {
        cui_color input_bg = mcode_ui_chrome_input_bg(ui);
        cui_color input_bdr = cui_color_of(ui, CUI_COLOR_BORDER);

        int flags = mcode_ui_draw_commit_msg_input(
            app, ui, "sc-commit-msg",
            app->sidebar_commit_msg, sizeof app->sidebar_commit_msg,
            placeholder, CUI_SIZE_SM, 13.0f, input_bg, input_bdr, 6.0f,
            workdir, staged_count > 0, has_changes && !commit_busy, MCODE_COMMIT_GEN_SIDEBAR);

        bool gen_auto_push_busy = mcode_ui_is_generating_commit_msg(app, MCODE_COMMIT_GEN_SIDEBAR) &&
                                  app->commit_gen_post_action != MCODE_POST_COMMIT_NONE &&
                                  strcmp(app->commit_gen_workdir, workdir) == 0;
        if ((flags & CUI_CHANGED) && gen_auto_push_busy) {
            mcode_ui_cancel_commit_msg_gen(app);
            gen_auto_push_busy = false;
        }

        bool can_commit = (!mcode_ui_str_is_blank(app->sidebar_commit_msg) && has_changes &&
                           !op_busy && !gen_auto_push_busy);
        if (can_commit && ((flags & CUI_SUBMITTED) ||
                           ((flags & CUI_FOCUSED) &&
                            cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_ENTER)))) {
            mcode_ui_perform_sidebar_commit(app, ui, workdir, MCODE_POST_COMMIT_NONE);
        }

        /* VS Code Source Control primary action button:
         * - Working tree / staged changes -> Commit split button
         * - No changes + unpublished branch (with remote) -> Publish Branch
         * - No changes + ahead/behind upstream -> Sync Changes [N↓] [M↑]
         * - No changes + clean & up to date -> disabled Commit split button */
        sc_primary_btn_mode mode = SC_BTN_COMMIT;
        if (op_busy || gen_auto_push_busy) {
            mode = SC_BTN_BUSY;
        } else if (has_changes) {
            mode = SC_BTN_COMMIT;
        } else if (can_publish) {
            mode = SC_BTN_PUBLISH;
        } else if (can_sync) {
            mode = SC_BTN_SYNC;
        } else {
            mode = SC_BTN_COMMIT;
        }

        bool has_accent = app_theme_has_accent(ui);
        cui_color active_bg = has_accent
            ? cui_color_of(ui, CUI_COLOR_ACCENT)
            : (dark ? CUI_RGBA(0x3a63b8ffu) : CUI_RGBA(0x2563ebffu));
        cui_color active_fg = has_accent
            ? cui_color_of(ui, CUI_COLOR_ACCENT_FOREGROUND)
            : CUI_RGBA(0xffffffffu);

        if (mode == SC_BTN_BUSY || mode == SC_BTN_SYNC || mode == SC_BTN_PUBLISH) {
            char btn_label[96] = "";
            char btn_tooltip[192] = "";
            const char *btn_icon = CUI_ICON_REFRESH_CW;

            if (mode == SC_BTN_BUSY) {
                const char *busy_text = "Syncing Changes...";
                if (gen_auto_push_busy) {
                    busy_text = "Generating Message...";
                } else if (commit_busy) {
                    busy_text = "Committing...";
                } else {
                    mcode_git_op_kind opk = mcode_ui_active_git_op_kind(app, workdir);
                    if (opk == MCODE_GIT_OP_PUBLISH) busy_text = "Publishing Branch...";
                    else if (opk == MCODE_GIT_OP_PUSH) busy_text = "Pushing...";
                    else if (opk == MCODE_GIT_OP_PULL) busy_text = "Pulling...";
                    else if (opk == MCODE_GIT_OP_FETCH) busy_text = "Fetching...";
                }
                snprintf(btn_label, sizeof btn_label, "%s###sc-primary-action", busy_text);
                snprintf(btn_tooltip, sizeof btn_tooltip, "%s", busy_text);
                btn_icon = NULL;
            } else if (mode == SC_BTN_PUBLISH) {
                btn_icon = CUI_ICON_UPLOAD;
                snprintf(btn_label, sizeof btn_label, "Publish Branch###sc-primary-action");
                snprintf(btn_tooltip, sizeof btn_tooltip, "Publish Branch \"%s\" to %s",
                         branch, (sync && sync->remote[0]) ? sync->remote : "origin");
            } else {
                btn_icon = CUI_ICON_REFRESH_CW;
                char sync_txt[64];
                format_sync_changes_text(sync, sync_txt, sizeof sync_txt);
                snprintf(btn_label, sizeof btn_label, "%s###sc-primary-action", sync_txt);
                const char *up = (sync && sync->upstream[0]) ? sync->upstream : "remote";
                if (sync->behind > 0 && sync->ahead > 0) {
                    snprintf(btn_tooltip, sizeof btn_tooltip,
                             "Synchronize Changes — Pull %d and push %d commits (%s)",
                             sync->behind, sync->ahead, up);
                } else if (sync->behind > 0) {
                    snprintf(btn_tooltip, sizeof btn_tooltip,
                             "Synchronize Changes — Pull %d %s from %s",
                             sync->behind, sync->behind == 1 ? "commit" : "commits", up);
                } else {
                    snprintf(btn_tooltip, sizeof btn_tooltip,
                             "Synchronize Changes — Push %d %s to %s",
                             sync->ahead, sync->ahead == 1 ? "commit" : "commits", up);
                }
            }

            bool btn_disabled = (mode == SC_BTN_BUSY) || (app->git_op != NULL) ||
                                app->remote_git_op_active || app->remote_commit_active;
            if (cui_button(ui, btn_label,
                           .variant = btn_disabled ? CUI_BUTTON_SECONDARY : CUI_BUTTON_PRIMARY,
                           .size = CUI_SIZE_SM,
                           .font_size = 13.0f,
                           .icon = btn_icon,
                           .disabled = btn_disabled,
                           .loading = (mode == SC_BTN_BUSY),
                           .full_width = true,
                           .bg = btn_disabled ? (cui_color){ 0 } : active_bg,
                           .color = btn_disabled ? (cui_color){ 0 } : active_fg,
                           .radius = 6.0f,
                           .tooltip = btn_tooltip)) {
                if (mode == SC_BTN_SYNC) {
                    mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_SYNC, workdir, false);
                } else if (mode == SC_BTN_PUBLISH) {
                    mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_PUBLISH, workdir, false);
                }
            }
        } else {
            /* CUI dims disabled buttons via per-primitive opacity (0.45), so using
             * dark accent_foreground on a chrome-mixed dark fill collapses contrast.
             * Paint the muted split pill on the row and use theme foreground text. */
            cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
            cui_color disabled_bg = cui_mix(mcode_ui_chrome_bg(ui), active_bg,
                                            dark ? 0.20f : 0.12f);
            cui_color disabled_bdr = cui_mix(mcode_ui_chrome_bg(ui), active_bg,
                                             dark ? 0.40f : 0.28f);
            cui_color div_bg = has_changes
                ? cui_alpha(active_fg, 0.22f)
                : cui_alpha(fg, dark ? 0.14f : 0.12f);

            cui_row(ui, .width = CUI_FILL, .gap = 0, .radius = 6.0f, .clip = true,
                    .bg = has_changes ? active_bg : disabled_bg,
                    .border = has_changes ? 0.0f : 1.0f,
                    .border_color = disabled_bdr,
                    .align = CUI_ALIGN_STRETCH) {
                if (cui_button(ui, "Commit###sc-primary-action",
                               .variant = has_changes ? CUI_BUTTON_PRIMARY : CUI_BUTTON_GHOST,
                               .size = CUI_SIZE_SM,
                               .font_size = 13.0f,
                               .icon = CUI_ICON_CHECK,
                               .disabled = !has_changes,
                               .full_width = true,
                               .bg = has_changes ? active_bg : (cui_color){ 0 },
                               .color = has_changes ? active_fg : fg,
                               .radius = -1.0f,
                               .tooltip = has_changes
                                   ? (staged_count > 0 ? "Commit Staged Changes" : "Commit All Changes")
                                   : "No changes to commit")) {
                    mcode_ui_perform_sidebar_commit(app, ui, workdir, MCODE_POST_COMMIT_NONE);
                }

                cui_box(ui, .width = CUI_PX(1), .height = CUI_FILL,
                        .bg = div_bg) {}

                if (cui_icon_button(ui, CUI_ICON_CHEVRON_DOWN,
                                    .variant = has_changes ? CUI_BUTTON_PRIMARY : CUI_BUTTON_GHOST,
                                    .size = CUI_SIZE_SM,
                                    .width = CUI_PX(28),
                                    .bg = has_changes ? active_bg : (cui_color){ 0 },
                                    .color = has_changes ? active_fg : cui_alpha(fg, 0.72f),
                                    .radius = -1.0f,
                                    .tooltip = "More Commit Actions")) {
                    cui_popover_toggle(ui, "sc-commit-more-pop");
                }

                bool close_pop = false;
                cui_popover(ui, "sc-commit-more-pop", .placement = CUI_PLACE_BOTTOM_END,
                            .width = 224, .pad = 5, .gap = 2) {
                    cui_column(ui, .width = CUI_FILL, .gap = 2) {
                        if (draw_commit_menu_item(ui, "sc-act-cpush", CUI_ICON_UPLOAD,
                                                  "Commit & Push",
                                                  !can_commit || !(sync && sync->has_remote))) {
                            mcode_ui_perform_sidebar_commit(app, ui, workdir, MCODE_POST_COMMIT_PUSH);
                            close_pop = true;
                        }
                        if (draw_commit_menu_item(ui, "sc-act-csync", CUI_ICON_REFRESH_CW,
                                                  "Commit & Sync",
                                                  !can_commit || !(sync && (sync->has_upstream || sync->has_remote)))) {
                            mcode_ui_perform_sidebar_commit(app, ui, workdir, MCODE_POST_COMMIT_SYNC);
                            close_pop = true;
                        }
                        cui_separator(ui);
                        if (can_publish) {
                            if (draw_commit_menu_item(ui, "sc-act-publish", CUI_ICON_UPLOAD,
                                                      "Publish Branch", op_busy)) {
                                mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_PUBLISH, workdir, false);
                                close_pop = true;
                            }
                        } else {
                            char sync_item[64];
                            format_sync_changes_text(sync, sync_item, sizeof sync_item);
                            if (draw_commit_menu_item(ui, "sc-act-sync", CUI_ICON_REFRESH_CW,
                                                      sync_item, op_busy || !can_pull_remote)) {
                                mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_SYNC, workdir, false);
                                close_pop = true;
                            }
                        }
                        if (draw_commit_menu_item(ui, "sc-act-pull", CUI_ICON_DOWNLOAD,
                                                  "Pull", op_busy || !can_pull_remote)) {
                            mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_PULL, workdir, false);
                            close_pop = true;
                        }
                        if (draw_commit_menu_item(ui, "sc-act-push", CUI_ICON_ARROW_UP_RIGHT,
                                                  "Push", op_busy || !can_push_remote)) {
                            mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_PUSH, workdir, false);
                            close_pop = true;
                        }
                        if (draw_commit_menu_item(ui, "sc-act-fetch", CUI_ICON_ROTATE_CCW,
                                                  "Fetch", op_busy || !(sync && sync->has_remote))) {
                            mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_FETCH, workdir, false);
                            close_pop = true;
                        }
                        if (draw_commit_menu_item(ui, "sc-act-pr", CUI_ICON_GIT_BRANCH,
                                                  "Push & Create PR...", !thread || op_busy)) {
                            mcode_app_action_create_pr(ui, app);
                            close_pop = true;
                        }
                        cui_separator(ui);
                        if (draw_commit_menu_item(ui, "sc-act-stage-all", CUI_ICON_PLUS,
                                                  "Stage All Changes", unstaged_count == 0)) {
                            if (mcode_remote_ws_is_set(&app->git_remote) &&
                                strcmp(app->git_workdir, workdir) == 0) {
                                if (!mcode_remote_git_action(app->remote, &app->git_remote, "stage_all",
                                                             NULL, NULL, NULL, false, false, NULL, 0)) {
                                    app_chrome_notify(app->chrome, ui, "Remote machine is not connected.", CUI_TONE_DANGER);
                                }
                            } else {
                                char err[256] = "";
                                if (mcode_git_stage_all(workdir, err, sizeof err)) {
                                    promote_project_for_workdir(app, workdir);
                                    mcode_ui_refresh_workspace_git(app);
                                } else if (err[0]) {
                                    app_chrome_notify(app->chrome, ui, err, CUI_TONE_DANGER);
                                }
                            }
                            close_pop = true;
                        }
                        if (draw_commit_menu_item(ui, "sc-act-unstage-all", CUI_ICON_MINUS,
                                                  "Unstage All Changes", staged_count == 0)) {
                            if (mcode_remote_ws_is_set(&app->git_remote) &&
                                strcmp(app->git_workdir, workdir) == 0) {
                                if (!mcode_remote_git_action(app->remote, &app->git_remote, "unstage_all",
                                                             NULL, NULL, NULL, false, false, NULL, 0)) {
                                    app_chrome_notify(app->chrome, ui, "Remote machine is not connected.", CUI_TONE_DANGER);
                                }
                            } else {
                                char err[256] = "";
                                if (mcode_git_unstage_all(workdir, err, sizeof err)) {
                                    promote_project_for_workdir(app, workdir);
                                    mcode_ui_refresh_workspace_git(app);
                                } else if (err[0]) {
                                    app_chrome_notify(app->chrome, ui, err, CUI_TONE_DANGER);
                                }
                            }
                            close_pop = true;
                        }
                        if (draw_commit_menu_item(ui, "sc-act-discard-all", CUI_ICON_UNDO_2,
                                                  "Discard All Changes...", unstaged_count == 0)) {
                            mcode_ui_open_discard_all_dialog(app, workdir);
                            close_pop = true;
                        }
                        if (draw_commit_menu_item(ui, "sc-act-dlg", CUI_ICON_SQUARE_PEN,
                                                  "Commit Dialog...", !thread)) {
                            mcode_app_action_commit(ui, app);
                            close_pop = true;
                        }
                    }
                }
                if (close_pop) {
                    cui_popover_close(ui, "sc-commit-more-pop");
                }
            }
        }
    }
}

static void draw_change_group_header(mcode_app *app, cui_ctx *ui, const char *workdir,
                                     const char *id_prefix, const char *title,
                                     int count, bool *expanded, bool is_staged_group,
                                     bool persist_toggle) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    bool hover_blocked = mcode_ui_any_modal_open(app) || app->file_ctx_open;

    cui_push_id(ui, id_prefix);
    cui_vec2 mp = cui_mouse_pos(ui);
    cui_id row_id = cui_make_id(ui, "row");
    cui_id hid = cui_make_id(ui, "hdr");
    cui_id did = cui_make_id(ui, "discard");
    cui_id aid = cui_make_id(ui, "act");
    bool row_hov = !hover_blocked && rect_contains(cui_get_rect(ui, row_id), mp);
    bool hdr_hov = !hover_blocked && rect_contains(cui_get_rect(ui, hid), mp);
    bool discard_hov = !hover_blocked && rect_contains(cui_get_rect(ui, did), mp);
    bool act_hov = !hover_blocked && rect_contains(cui_get_rect(ui, aid), mp);
    bool show_actions = (row_hov || hdr_hov || discard_hov || act_hov) &&
                        count > 0 && workdir && workdir[0];

    cui_row(ui, .id = "row", .width = CUI_FILL, .pad_left = 6, .pad_right = 8, .gap = 2,
            .align = CUI_ALIGN_CENTER) {
        bool clicked = cui_card_begin(ui, &(cui_card_opts){
            .id = "hdr",
            .dir = CUI_ROW,
            .align = CUI_ALIGN_CENTER,
            .width = CUI_FILL,
            .pad_x = 4,
            .pad_y = 4,
            .gap = 5,
            .hoverable = true,
            .border = -1.0f,
            .radius = 5.0f,
            .bg = hdr_hov ? right_hover_bg(ui, dark ? 0.06f : 0.045f)
                          : CUI_RGBA(0x00000001u),
        });
        cui_icon(ui, *expanded ? CUI_ICON_CHEVRON_DOWN : CUI_ICON_CHEVRON_RIGHT,
                 12.0f, cui_alpha(fg, hdr_hov ? 0.78f : 0.55f));
        cui_text(ui, title, .font = CUI_FONT_MEDIUM, .size = 13.0f,
                 .color = CUI_COLOR_FOREGROUND, .width = CUI_FILL, .nowrap = true);
        cui_card_end(ui);

        if (clicked) {
            *expanded = !(*expanded);
            if (persist_toggle) mcode_ui_mark_dirty(app);
        }

        if (show_actions) {
            if (!is_staged_group) {
                bool discard_clicked = cui_card_begin(ui, &(cui_card_opts){
                    .id = "discard",
                    .width = CUI_PX(22),
                    .height = CUI_PX(22),
                    .pad = 1,
                    .hoverable = true,
                    .border = -1.0f,
                    .radius = 5.0f,
                    .bg = discard_hov ? right_hover_bg(ui, dark ? 0.12f : 0.08f)
                                      : CUI_RGBA(0x00000001u),
                });
                cui_box(ui, .width = CUI_FILL, .height = CUI_FILL,
                        .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                    cui_icon(ui, CUI_ICON_UNDO_2, 12.0f,
                             discard_hov ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_MUTED);
                }
                cui_card_end(ui);
                cui_tooltip(ui, "Discard All Changes");
                if (discard_clicked) {
                    mcode_ui_open_discard_all_dialog(app, workdir);
                }
            }

            bool act_clicked = cui_card_begin(ui, &(cui_card_opts){
                .id = "act",
                .width = CUI_PX(22),
                .height = CUI_PX(22),
                .pad = 1,
                .hoverable = true,
                .border = -1.0f,
                .radius = 5.0f,
                .bg = act_hov ? right_hover_bg(ui, dark ? 0.12f : 0.08f)
                              : CUI_RGBA(0x00000001u),
            });
            cui_box(ui, .width = CUI_FILL, .height = CUI_FILL,
                    .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                cui_icon(ui, is_staged_group ? CUI_ICON_MINUS : CUI_ICON_PLUS, 12.0f,
                         act_hov ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_MUTED);
            }
            cui_card_end(ui);
            cui_tooltip(ui, is_staged_group ? "Unstage All Changes" : "Stage All Changes");
            if (act_clicked) {
                if (mcode_remote_ws_is_set(&app->git_remote) &&
                    strcmp(app->git_workdir, workdir) == 0) {
                    if (!mcode_remote_git_action(app->remote, &app->git_remote,
                                                 is_staged_group ? "unstage_all" : "stage_all",
                                                 NULL, NULL, NULL, false, false, NULL, 0)) {
                        app_chrome_notify(app->chrome, ui, "Remote machine is not connected.", CUI_TONE_DANGER);
                    }
                } else {
                    char err[256] = "";
                    bool ok = is_staged_group
                        ? mcode_git_unstage_all(workdir, err, sizeof err)
                        : mcode_git_stage_all(workdir, err, sizeof err);
                    if (ok) {
                        promote_project_for_workdir(app, workdir);
                        mcode_ui_refresh_workspace_git(app);
                    } else if (err[0]) {
                        app_chrome_notify(app->chrome, ui, err, CUI_TONE_DANGER);
                    }
                }
            }
        }

        /* VS Code-style circular/pill count badge */
        char cnt_buf[16];
        snprintf(cnt_buf, sizeof cnt_buf, "%d", count);
        cui_box(ui, .pad_x = 6, .pad_y = 1, .radius = 9.0f,
                .bg = cui_alpha(fg, dark ? 0.14f : 0.10f),
                .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
            cui_text(ui, cnt_buf, .font = CUI_FONT_MEDIUM, .size = 11.5f,
                     .color = cui_alpha(fg, 0.85f), .tabular = true, .nowrap = true);
        }
    }
    cui_pop_id(ui);
}

static void draw_filename_text(cui_ctx *ui, const char *box_id, const char *strike_id,
                               const char *text, cui_font font, float size,
                               cui_color color, bool strikethrough) {
    cui_color col = cui_color_of(ui, color);
    cui_box(ui, .id = box_id, .dir = CUI_STACK, .justify = CUI_JUSTIFY_CENTER) {
        cui_text(ui, text, .font = font, .size = size, .color = col, .nowrap = true);
        app_chrome_suppress_last_text_tooltip(ui);
        if (strikethrough) {
            cui_box(ui, .id = strike_id, .width = CUI_FILL, .height = CUI_PX(1),
                    .bg = cui_alpha(col, 0.85f)) {}
        }
    }
}

/* Returns true if the list was mutated (e.g. stage/unstage triggered a refresh). */
static bool draw_change_file_rows(mcode_app *app, cui_ctx *ui, const char *workdir,
                                  bool want_staged, float list_w) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    float font_scale = (cui_theme_get(ui)->font_scale > 0.0f)
        ? cui_theme_get(ui)->font_scale : 1.0f;
    bool mutated = false;
    bool always_counts = always_show_change_counts(app);

    for (int i = 0; i < app->git_file_count; ++i) {
        const mcode_diff_file *f = &app->git_files[i];
        if (f->staged != want_staged) continue;

        bool selected = false;
        if (app->active_tab >= 0 && app->active_tab < app->tab_count) {
            const mcode_inspector_tab *at = &app->tabs[app->active_tab];
            selected = (at->kind == MCODE_TAB_DIFF &&
                        at->staged == f->staged &&
                        strcmp(at->rel_path, f->path) == 0);
        }

        char dir_part[384];
        const char *base_name = "";
        mcode_ui_split_path_dir_base(f->path, dir_part, sizeof dir_part, &base_name);

        cui_push_id(ui, want_staged ? "stg" : "chg");
        cui_push_id_int(ui, i);
        cui_vec2 mp = cui_mouse_pos(ui);
        cui_id row_id = cui_make_id(ui, "change-line");
        cui_id btn_id = cui_make_id(ui, "stgbtn");
        cui_id disc_id = cui_make_id(ui, "discbtn");
        bool row_hov = rect_contains(cui_get_rect(ui, row_id), mp);
        bool btn_hov = rect_contains(cui_get_rect(ui, btn_id), mp);
        bool disc_hov = !want_staged && rect_contains(cui_get_rect(ui, disc_id), mp);

        cui_color sel_tint = app_theme_has_accent(ui)
            ? cui_color_of(ui, CUI_COLOR_ACCENT)
            : cui_color_of(ui, CUI_COLOR_INFO);
        cui_color row_bg = selected
            ? cui_mix(mcode_ui_chrome_bg(ui), sel_tint, dark ? 0.20f : 0.14f)
            : (row_hov ? right_hover_bg(ui, dark ? 0.065f : 0.045f)
                       : CUI_RGBA(0x00000001u));

        const char *st_lbl = display_git_status_letter(f->status, f->untracked);
        cui_font name_font = selected ? CUI_FONT_MEDIUM : CUI_FONT_BODY;
        bool show_btns = row_hov && workdir && workdir[0];
        bool has_add = f->added > 0;
        bool has_rem = f->removed > 0;
        bool show_stats = (row_hov || always_counts) && (has_add || has_rem);
        char add_buf[24] = "";
        char rem_buf[24] = "";
        float stats_w = 0.0f;
        if (show_stats) {
            if (has_add) {
                snprintf(add_buf, sizeof add_buf, "+%d", f->added);
                stats_w += ceilf(cui_measure_text(ui, CUI_FONT_MONO, 10.5f * font_scale,
                                                  add_buf, -1).width * 4.0f) / 4.0f;
            }
            if (has_rem) {
                snprintf(rem_buf, sizeof rem_buf, "-%d", f->removed);
                if (has_add) stats_w += 3.0f;
                stats_w += ceilf(cui_measure_text(ui, CUI_FONT_MONO, 10.5f * font_scale,
                                                  rem_buf, -1).width * 4.0f) / 4.0f;
            }
        }
        bool show_dir = (dir_part[0] != '\0');
        if (show_dir && list_w > 0.0f) {
            float btns_w = show_btns ? (want_staged ? 22.0f : 44.0f) : 0.0f;
            float st_w = ceilf(cui_measure_text(ui, CUI_FONT_MEDIUM, 11.5f * font_scale,
                                                st_lbl, -1).width * 4.0f) / 4.0f;
            float name_w = ceilf(cui_measure_text(ui, name_font, 13.0f * font_scale,
                                                  base_name, -1).width * 4.0f) / 4.0f;
            float dir_pref = ceilf(cui_measure_text(ui, CUI_FONT_BODY, 11.5f * font_scale,
                                                    dir_part, -1).width * 4.0f) / 4.0f;
            /* Hide dir_part when less than CUI's nowrap minimum remains so it never shrinks base_name. */
            float dir_min = fminf(dir_pref, ceilf(11.5f * font_scale * 2.5f * 4.0f) / 4.0f);
            float stats_extra = show_stats ? (stats_w + 6.0f) : 0.0f;
            float avail_w = list_w - btns_w - 44.0f - st_w - stats_extra;
            show_dir = (avail_w >= name_w + 6.0f + dir_min + 0.5f);
        }

        cui_row(ui, .id = "change-line", .width = CUI_FILL, .gap = 2, .align = CUI_ALIGN_CENTER) {
            bool clicked = cui_card_begin(ui, &(cui_card_opts){
                .id = "row",
                .dir = CUI_ROW,
                .align = CUI_ALIGN_CENTER,
                .width = CUI_FILL,
                .pad_x = 8,
                .pad_y = 3,
                .gap = 6,
                .hoverable = true,
                .border = -1.0f,
                .radius = 5.0f,
                .bg = row_bg,
            });

            bool is_deleted = (strcmp(f->status, "D") == 0);
            cui_color name_col = selected
                ? cui_color_of(ui, CUI_COLOR_FOREGROUND)
                : cui_mix(cui_color_of(ui, CUI_COLOR_FOREGROUND),
                          cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY),
                          0.20f);

            mcode_ui_draw_file_type_icon(ui, base_name, false);

            cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER, .clip = true) {
                draw_filename_text(ui, "fname", "fname-strike", base_name,
                                   name_font, 13.0f, name_col, is_deleted);
                if (show_dir) {
                    cui_text(ui, dir_part, .size = 11.5f,
                             .color = CUI_COLOR_TEXT_MUTED,
                             .width = CUI_FILL, .nowrap = true);
                    app_chrome_suppress_last_text_tooltip(ui);
                }
            }

            if (show_stats) {
                cui_row(ui, .id = "dstats", .gap = 3, .align = CUI_ALIGN_CENTER,
                        .min_width = stats_w) {
                    if (has_add) {
                        cui_text(ui, add_buf, .font = CUI_FONT_MONO, .size = 10.5f,
                                 .color = color_for_git_status_char(ui, 'A'),
                                 .tabular = true, .nowrap = true);
                        app_chrome_suppress_last_text_tooltip(ui);
                    }
                    if (has_rem) {
                        cui_text(ui, rem_buf, .font = CUI_FONT_MONO, .size = 10.5f,
                                 .color = color_for_git_status_char(ui, 'D'),
                                 .tabular = true, .nowrap = true);
                        app_chrome_suppress_last_text_tooltip(ui);
                    }
                }
            }

            cui_text(ui, st_lbl, .font = CUI_FONT_MEDIUM, .size = 11.5f,
                     .color = color_for_git_status_char(ui, st_lbl[0]),
                     .nowrap = true);
            app_chrome_suppress_last_text_tooltip(ui);

            cui_card_end(ui);

            bool rclick = cui_last_hovered(ui) && cui_mouse_clicked(ui, CUI_MOUSE_RIGHT);

            /* Context menu */
            char path_copy[512];
            snprintf(path_copy, sizeof path_copy, "%s", f->path);
            bool is_untracked = f->untracked;
            bool is_conflicted = f->conflicted;

            if (rclick) {
                open_file_context_menu(app, ui, MCODE_FILE_CTX_CHANGE,
                                       i, false, false, want_staged, is_deleted,
                                       is_untracked, is_conflicted,
                                       workdir, path_copy);
            }

            if (show_btns) {
                cui_color btn_bg = right_hover_bg(ui, dark ? 0.14f : 0.10f);
                if (!want_staged &&
                    draw_mini_icon_btn(ui, "discbtn", CUI_ICON_UNDO_2, 20.0f, 11.5f, 4.0f,
                                       disc_hov, btn_bg, CUI_COLOR_DANGER,
                                       is_untracked ? "Delete Untracked File" : "Discard File Changes") &&
                    !mutated) {
                    mcode_ui_open_discard_file_dialog(app, workdir, path_copy, is_untracked);
                }
                if (draw_mini_icon_btn(ui, "stgbtn", want_staged ? CUI_ICON_MINUS : CUI_ICON_PLUS,
                                       20.0f, 11.5f, 4.0f, btn_hov, btn_bg, CUI_COLOR_FOREGROUND,
                                       want_staged ? "Unstage Changes" : "Stage Changes") &&
                    !mutated) {
                    if (mcode_remote_ws_is_set(&app->git_remote) &&
                        strcmp(app->git_workdir, workdir) == 0) {
                        if (!mcode_remote_git_action(app->remote, &app->git_remote,
                                                     want_staged ? "unstage" : "stage",
                                                     path_copy, NULL, NULL, false, false, NULL, 0)) {
                            app_chrome_notify(app->chrome, ui, "Remote machine is not connected.", CUI_TONE_DANGER);
                        }
                        mutated = true;
                    } else {
                        char err[256] = "";
                        bool ok = want_staged
                            ? mcode_git_unstage_file(workdir, path_copy, err, sizeof err)
                            : mcode_git_stage_file(workdir, path_copy, err, sizeof err);
                        if (ok) {
                            promote_project_for_workdir(app, workdir);
                            mcode_ui_refresh_workspace_git(app);
                            mutated = true;
                        } else if (err[0]) {
                            app_chrome_notify(app->chrome, ui, err, CUI_TONE_DANGER);
                        }
                    }
                }
            }

            if (clicked && !mutated && !app->file_ctx_open && !app->file_ctx_swallow_left) {
                mcode_ui_open_diff_file(app, i);
            }
        }

        cui_pop_id(ui);
        cui_pop_id(ui);
        if (mutated) break;
    }
    return mutated;
}

static void draw_source_control_lists(mcode_app *app, cui_ctx *ui, mcode_project *proj,
                                      const char *workdir, bool has_git) {
    cui_color bg = right_sidebar_bg(ui);

    if (proj && !has_git) {
        cui_column(ui, .width = CUI_FILL, .pad_x = 14, .pad_y = 12, .gap = 8,
                   .align = CUI_ALIGN_START) {
            cui_text(ui, "Not a Git repository.", .size = 13.0f,
                     .color = CUI_COLOR_TEXT_MUTED);
            if (cui_button(ui, "Initialize Git Repo", .variant = CUI_BUTTON_SECONDARY,
                           .size = CUI_SIZE_SM, .icon = CUI_ICON_GIT_BRANCH)) {
                mcode_ui_init_project_git(app, ui, proj);
            }
        }
        return;
    }

    int staged_count = 0, unstaged_count = 0;
    count_git_groups(app, &staged_count, &unstaged_count);

    char changes_scroll_id[48];
    mcode_ui_ws_scroll_id(app, "sc-changes-scroll", changes_scroll_id, sizeof changes_scroll_id);
    cui_scroll(ui, .id = changes_scroll_id, .width = CUI_FILL, .height = CUI_FILL,
               .gap = 0, .fade_edges = true, .fade_color = bg) {
        cui_rect col_r = cui_get_rect(ui, cui_make_id(ui, "sc-changes-col"));
        float list_w = col_r.w > 14.0f ? col_r.w - 14.0f : 0.0f;
        cui_column(ui, .id = "sc-changes-col", .width = CUI_FILL, .pad_left = 4, .pad_right = 10,
                   .pad_top = 0, .pad_bottom = 6, .gap = 1) {
            bool mutated = false;
            if (staged_count > 0) {
                draw_change_group_header(app, ui, workdir, "sc-grp-staged",
                                         "Staged Changes", staged_count,
                                         &app->staged_expanded, true, false);
                if (app->staged_expanded) {
                    mutated = draw_change_file_rows(app, ui, workdir, true, list_w);
                }
                cui_gap(ui, 3);
            }

            if (!mutated) {
                /* When Staged Changes is also visible, show the Unstaged "Changes" subgroup header too */
                if (staged_count > 0) {
                    draw_change_group_header(app, ui, workdir, "sc-grp-unstaged",
                                             "Changes", unstaged_count,
                                             &app->store.changes_expanded, false, true);
                }
                if (app->store.changes_expanded && unstaged_count > 0) {
                    (void)draw_change_file_rows(app, ui, workdir, false, list_w);
                }
            }
        }
    }
}

static void close_tabs_for_deleted_path(mcode_app *app, const char *workdir, const char *target) {
    if (!app || !workdir || !target || !target[0]) return;
    size_t tlen = strlen(target);
    while (tlen > 0 && target[tlen - 1] == '/') --tlen;
    for (int t = app->tab_count - 1; t >= 0; --t) {
        if (app->tabs[t].kind != MCODE_TAB_FILE ||
            strcmp(app->tabs[t].workdir, workdir) != 0) {
            continue;
        }
        if (strcmp(app->tabs[t].rel_path, target) == 0 ||
            (tlen > 0 &&
             strncmp(app->tabs[t].rel_path, target, tlen) == 0 &&
             app->tabs[t].rel_path[tlen] == '/')) {
            mcode_ui_close_inspector_tab(app, t);
        }
    }
}

static void delete_file_tree_paths(mcode_app *app, cui_ctx *ui, const char *workdir,
                                   char (*paths)[512], int count) {
    if (!app || !workdir || !workdir[0] || !paths || count <= 0) return;

    if (mcode_remote_ws_is_set(&app->git_remote) && strcmp(app->git_workdir, workdir) == 0) {
        if (!mcode_ui_remote_ws_is_ready(app, &app->git_remote) ||
            !mcode_remote_fs_delete(app->remote, &app->git_remote,
                                    (const char (*)[512])paths, count, NULL, 0)) {
            if (ui && app->chrome) {
                app_chrome_notify(app->chrome, ui, "Could not delete on remote host.", CUI_TONE_DANGER);
            }
        }
        return;
    }

    int deleted = 0;
    int failed = 0;
    char first_err[256] = "";
    char last_deleted[512] = "";

    for (int i = 0; i < count; ++i) {
        const char *p = paths[i];
        if (!p[0]) continue;
        /* Skip descendants when an ancestor directory is already in this delete batch. */
        bool covered = false;
        for (int j = 0; j < count; ++j) {
            if (i == j || !paths[j][0]) continue;
            size_t alen = strlen(paths[j]);
            while (alen > 0 && paths[j][alen - 1] == '/') --alen;
            if (alen > 0 && strncmp(p, paths[j], alen) == 0 && p[alen] == '/') {
                covered = true;
                break;
            }
        }
        if (covered) continue;

        char err[256] = "";
        if (mcode_file_delete(workdir, p, err, sizeof err)) {
            close_tabs_for_deleted_path(app, workdir, p);
            snprintf(last_deleted, sizeof last_deleted, "%s", p);
            ++deleted;
        } else {
            if (!first_err[0]) {
                snprintf(first_err, sizeof first_err, "%s", err[0] ? err : "Delete failed.");
            }
            ++failed;
        }
    }

    mcode_file_tree_clear_selection(&app->file_tree);
    if (deleted > 0) {
        mcode_ui_refresh_workspace_git(app);
    }

    if (ui && app->chrome) {
        char msg[320];
        if (failed == 0 && deleted == 1) {
            const char *base = strrchr(last_deleted, '/');
            snprintf(msg, sizeof msg, "Deleted %s.", base ? base + 1 : last_deleted);
            app_chrome_notify(app->chrome, ui, msg, CUI_TONE_INFO);
        } else if (failed == 0 && deleted > 1) {
            snprintf(msg, sizeof msg, "Deleted %d items.", deleted);
            app_chrome_notify(app->chrome, ui, msg, CUI_TONE_INFO);
        } else if (failed > 0 && deleted == 0) {
            app_chrome_notify(app->chrome, ui, first_err[0] ? first_err : "Delete failed.",
                              CUI_TONE_DANGER);
        } else if (failed > 0 && deleted > 0) {
            snprintf(msg, sizeof msg, "Deleted %d; %d failed: %s",
                     deleted, failed, first_err[0] ? first_err : "Delete failed.");
            app_chrome_notify(app->chrome, ui, msg, CUI_TONE_WARNING);
        }
    }
}

static void delete_selected_file_tree_items(mcode_app *app, cui_ctx *ui, const char *workdir,
                                            const char *fallback_rel) {
    if (!app || !workdir || !workdir[0]) return;
    int sel_count = mcode_file_tree_selected_count(&app->file_tree);
    if (sel_count > 0 && app->file_tree.count > 0) {
        char (*paths)[512] = malloc((size_t)sel_count * sizeof *paths);
        if (!paths) return;
        int n = 0;
        for (int i = 0; i < app->file_tree.count && n < sel_count; ++i) {
            if (app->file_tree.nodes[i].selected) {
                snprintf(paths[n], sizeof paths[n], "%s", app->file_tree.nodes[i].rel_path);
                ++n;
            }
        }
        delete_file_tree_paths(app, ui, workdir, paths, n);
        free(paths);
    } else if (fallback_rel && fallback_rel[0]) {
        char one[1][512];
        snprintf(one[0], sizeof one[0], "%s", fallback_rel);
        delete_file_tree_paths(app, ui, workdir, one, 1);
    }
}

static void update_file_drag(mcode_app *app, cui_ctx *ui, const char *workdir) {
    mcode_file_drag *drag = &app->file_drag;
    drag->target = -2;
    if (!drag->row || drag->cancelled) return;

    /* Watcher refreshes can rebuild the tree between press and release. */
    mcode_file_tree *tree = &app->file_tree;
    int source = -1;
    if (strcmp(drag->workdir, workdir) == 0 && strcmp(tree->root_path, workdir) == 0) {
        for (int i = 0; i < tree->count; ++i) {
            if (strcmp(tree->nodes[i].rel_path, drag->source) == 0) {
                source = i;
                break;
            }
        }
    }
    if (source < 0 || (drag->active && !tree->nodes[source].selected)) {
        drag->cancelled = true;
        drag->active = false;
        return;
    }
    cui_vec2 pos = cui_mouse_pos(ui);
    float dx = pos.x - drag->origin.x, dy = pos.y - drag->origin.y;
    if (!drag->active && dx * dx + dy * dy >= 25.0f) {
        drag->active = true;
        if (!tree->nodes[source].selected) mcode_file_tree_select_only(tree, source);
    }
}

static bool selected_ancestor(const mcode_file_tree *tree, int idx) {
    for (; idx >= 0; idx = tree->nodes[idx].parent_idx) {
        if (tree->nodes[idx].selected) return true;
    }
    return false;
}

static bool can_drop_files(const mcode_file_tree *tree, int target) {
    if (selected_ancestor(tree, target)) return false;
    for (int i = 0; i < tree->count; ++i) {
        const mcode_fs_node *node = &tree->nodes[i];
        if (node->selected && node->parent_idx != target &&
            !selected_ancestor(tree, node->parent_idx)) return true;
    }
    return false;
}

static void move_selected_files(mcode_app *app, cui_ctx *ui, const char *workdir, int target) {
    mcode_file_tree *tree = &app->file_tree;
    const char *dir = target >= 0 ? tree->nodes[target].rel_path : "";
    if (mcode_remote_ws_is_set(&app->git_remote) && strcmp(app->git_workdir, workdir) == 0) {
        int sent = 0;
        for (int i = 0; i < tree->count; ++i) {
            mcode_fs_node *node = &tree->nodes[i];
            if (!node->selected || node->parent_idx == target ||
                selected_ancestor(tree, node->parent_idx)) continue;
            char dest[512];
            int n = snprintf(dest, sizeof dest, "%s%s%s", dir, dir[0] ? "/" : "", node->name);
            if (n < 0 || (size_t)n >= sizeof dest) continue;
            if (mcode_remote_fs_rename(app->remote, &app->git_remote, node->rel_path, dest, NULL, 0)) {
                ++sent;
            }
        }
        if (sent > 0 && target >= 0) tree->nodes[target].expanded = true;
        if (sent == 0 && ui) {
            app_chrome_notify(app->chrome, ui, "Could not move remote item.", CUI_TONE_DANGER);
        }
        return;
    }
    int moved = 0, failed = 0;
    char first_err[256] = "";
    for (int i = 0; i < tree->count; ++i) {
        mcode_fs_node *node = &tree->nodes[i];
        if (!node->selected || node->parent_idx == target ||
            selected_ancestor(tree, node->parent_idx)) continue;

        char dest[512], err[256] = "";
        int n = snprintf(dest, sizeof dest, "%s%s%s", dir, dir[0] ? "/" : "", node->name);
        if (n < 0 || (size_t)n >= sizeof dest) {
            snprintf(err, sizeof err, "Destination path is too long.");
        } else if (mcode_ui_rename_path(app, workdir, node->rel_path, dest, err, sizeof err)) {
            /* Refresh restores selection and expanded folders by relative path. */
            snprintf(node->rel_path, sizeof node->rel_path, "%s", dest);
            snprintf(tree->anchor_path, sizeof tree->anchor_path, "%s", dest);
            ++moved;
            continue;
        }
        if (!failed) snprintf(first_err, sizeof first_err, "%s", err[0] ? err : "Move failed.");
        ++failed;
    }
    if (moved) {
        if (target >= 0) tree->nodes[target].expanded = true;
        mcode_ui_refresh_workspace_git(app);
        if (tree->anchor_path[0]) {
            cui_push_id(ui, tree->anchor_path);
            cui_set_focus(ui, cui_make_id(ui, "fs-row"));
            cui_pop_id(ui);
        }
    }
    if (failed) {
        char msg[320];
        if (moved) snprintf(msg, sizeof msg, "Moved %d, failed to move %d. %s", moved, failed, first_err);
        else snprintf(msg, sizeof msg, "%s", first_err);
        app_chrome_notify(app->chrome, ui, msg, moved ? CUI_TONE_WARNING : CUI_TONE_DANGER);
    }
}

static void draw_files_header(mcode_app *app, cui_ctx *ui, const char *project_name,
                              const char *workdir) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    int sel_count = mcode_file_tree_selected_count(&app->file_tree);
    bool hover_blocked = mcode_ui_any_modal_open(app) || app->file_ctx_open;

    cui_vec2 mp = cui_mouse_pos(ui);
    cui_id row_id = cui_make_id(ui, "exp-proj-row");
    cui_id hid = cui_make_id(ui, "exp-proj-hdr");
    cui_id sid = cui_make_id(ui, "exp-search");
    cui_id nfid = cui_make_id(ui, "exp-new-file");
    cui_id ndid = cui_make_id(ui, "exp-new-dir");
    cui_id cid = cui_make_id(ui, "exp-collapse");
    cui_id rid = cui_make_id(ui, "exp-refresh");
    bool row_hov = !hover_blocked && rect_contains(cui_get_rect(ui, row_id), mp);
    bool hdr_hov = !hover_blocked && rect_contains(cui_get_rect(ui, hid), mp);
    bool dragging = app->file_drag.active;
    bool root_ok = dragging && can_drop_files(&app->file_tree, -1);
    bool any_hov = !dragging && (row_hov || hdr_hov);
    bool sch_hov = any_hov && rect_contains(cui_get_rect(ui, sid), mp);
    bool nf_hov = any_hov && rect_contains(cui_get_rect(ui, nfid), mp);
    bool nd_hov = any_hov && rect_contains(cui_get_rect(ui, ndid), mp);
    bool col_hov = any_hov && rect_contains(cui_get_rect(ui, cid), mp);
    bool ref_hov = any_hov && rect_contains(cui_get_rect(ui, rid), mp);

    cui_row(ui, .id = "exp-proj-row", .width = CUI_FILL, .pad_left = 6, .pad_right = 8,
            .pad_top = 2, .pad_bottom = 2, .gap = 2, .align = CUI_ALIGN_CENTER) {
        bool clicked = cui_card_begin(ui, &(cui_card_opts){
            .id = "exp-proj-hdr",
            .dir = CUI_ROW,
            .align = CUI_ALIGN_CENTER,
            .width = CUI_FILL,
            .pad_x = 4,
            .pad_y = 4,
            .gap = 5,
            .hoverable = true,
            .border = -1.0f,
            .radius = 5.0f,
            .bg = root_ok && hdr_hov ? cui_mix(right_sidebar_bg(ui), cui_color_of(ui, CUI_COLOR_INFO), 0.24f)
                : hdr_hov ? right_hover_bg(ui, dark ? 0.06f : 0.045f)
                          : CUI_RGBA(0x00000001u),
        });
        if (root_ok && cui_last_hovered(ui)) app->file_drag.target = -1;
        cui_icon(ui, app->store.files_expanded ? CUI_ICON_CHEVRON_DOWN : CUI_ICON_CHEVRON_RIGHT,
                 12.0f, cui_alpha(fg, hdr_hov ? 0.78f : 0.55f));
        cui_text(ui, (project_name && project_name[0]) ? project_name : "Files",
                 .font = CUI_FONT_MEDIUM, .size = 13.0f,
                 .color = CUI_COLOR_FOREGROUND, .width = CUI_FILL, .nowrap = true);
        if (root_ok) {
            cui_text(ui, "Move to root", .size = 11.5f, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
        } else if (sel_count > 1 && !any_hov) {
            char sel_lbl[32];
            snprintf(sel_lbl, sizeof sel_lbl, "%d selected", sel_count);
            cui_text(ui, sel_lbl, .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
        }
        cui_card_end(ui);

        if (cui_last_hovered(ui) && cui_mouse_clicked(ui, CUI_MOUSE_RIGHT)) {
            open_file_context_menu(app, ui, MCODE_FILE_CTX_FILES_HDR,
                                   -1, true, app->store.files_expanded, false, false,
                                   false, false, workdir, "");
        }

        if (clicked) {
            app->store.files_expanded = !app->store.files_expanded;
            mcode_ui_mark_dirty(app);
        }

        if (any_hov) {
            cui_color hbg = right_hover_bg(ui, dark ? 0.12f : 0.08f);
            if (workdir && workdir[0]) {
                if (draw_mini_icon_btn(ui, "exp-search", CUI_ICON_SEARCH, 22.0f, 11.5f, 5.0f,
                                       sch_hov, hbg, CUI_COLOR_FOREGROUND,
                                       "Search in Files  \xc2\xb7  " MCODE_MOD_LABEL " Shift G")) {
                    mcode_ui_open_project_search(app, ui);
                }
                if (draw_mini_icon_btn(ui, "exp-new-file", CUI_ICON_PLUS, 22.0f, 11.5f, 5.0f,
                                       nf_hov, hbg, CUI_COLOR_FOREGROUND, "New File...")) {
                    mcode_ui_open_fs_modal(app, MCODE_FS_MODAL_NEW_FILE, workdir, "");
                }
                if (draw_mini_icon_btn(ui, "exp-new-dir", CUI_ICON_FOLDER, 22.0f, 11.5f, 5.0f,
                                       nd_hov, hbg, CUI_COLOR_FOREGROUND, "New Folder...")) {
                    mcode_ui_open_fs_modal(app, MCODE_FS_MODAL_NEW_FOLDER, workdir, "");
                }
            }
            if (draw_mini_icon_btn(ui, "exp-collapse", CUI_ICON_MINIMIZE_2, 22.0f, 11.5f, 5.0f,
                                   col_hov, hbg, CUI_COLOR_FOREGROUND, "Collapse Folders in Explorer")) {
                mcode_file_tree_collapse_all(&app->file_tree);
            }
            if (draw_mini_icon_btn(ui, "exp-refresh", CUI_ICON_REFRESH_CW, 22.0f, 11.5f, 5.0f,
                                   ref_hov, hbg, CUI_COLOR_FOREGROUND, "Refresh Explorer")) {
                mcode_app_action_refresh_diff(ui, app);
            }
        }
    }
}

static int find_diff_index_for_path(const mcode_app *app, const char *rel_path) {
    if (!app || !rel_path) return -1;
    int staged_fallback = -1;
    for (int i = 0; i < app->git_file_count; ++i) {
        if (strcmp(app->git_files[i].path, rel_path) == 0) {
            if (!app->git_files[i].staged) return i;
            if (staged_fallback < 0) staged_fallback = i;
        }
    }
    return staged_fallback;
}

static mcode_quick_preview_fn s_test_quick_preview_fn = NULL;
static bool (*s_test_quick_preview_visible_fn)(void *user) = NULL;
static void *s_test_quick_preview_user = NULL;

void mcode_ui_set_test_quick_preview(mcode_quick_preview_fn fn,
                                     bool (*is_visible)(void *user), void *user) {
    s_test_quick_preview_fn = fn;
    s_test_quick_preview_visible_fn = is_visible;
    s_test_quick_preview_user = user;
}

static bool quick_preview_available(void) {
    return s_test_quick_preview_fn != NULL || app_quick_preview_supported();
}

static bool quick_preview_is_visible(void) {
    if (s_test_quick_preview_fn) {
        return s_test_quick_preview_visible_fn
            ? s_test_quick_preview_visible_fn(s_test_quick_preview_user)
            : false;
    }
    return app_quick_preview_is_visible();
}

static int find_first_visible_selected_file_rec(const mcode_file_tree *tree, int first_idx, int depth) {
    if (!tree || depth > 48) return -1;
    for (int idx = first_idx; idx >= 0 && idx < tree->count; idx = tree->nodes[idx].next_sibling) {
        const mcode_fs_node *n = &tree->nodes[idx];
        if (!n->is_dir && n->selected) return idx;
        if (n->is_dir && n->expanded && n->first_child >= 0) {
            int sub = find_first_visible_selected_file_rec(tree, n->first_child, depth + 1);
            if (sub >= 0) return sub;
        }
    }
    return -1;
}

static int find_selected_file_for_quick_preview(const mcode_file_tree *tree, int focused_idx) {
    if (!tree || tree->count <= 0) return -1;
    if (focused_idx >= 0 && focused_idx < tree->count &&
        !tree->nodes[focused_idx].is_dir && tree->nodes[focused_idx].selected) {
        return focused_idx;
    }
    if (tree->anchor_path[0]) {
        int aidx = mcode_file_tree_find_node(tree, tree->anchor_path);
        if (aidx >= 0 && aidx < tree->count &&
            !tree->nodes[aidx].is_dir && tree->nodes[aidx].selected) {
            return aidx;
        }
    }
    return find_first_visible_selected_file_rec(tree, tree->first_root, 0);
}

typedef struct {
    const mcode_file_tree *tree;
    const char *workdir;
    int preferred_idx;
    int start_idx;
    char (*paths)[MCODE_PATH_MAX];
    const char **ptrs;
    int count;
    int max_count;
} qp_collect_ctx;

static void collect_visible_selected_files_rec(qp_collect_ctx *c, int first_idx, int depth) {
    if (!c || !c->tree || depth > 48 || c->count >= c->max_count) return;
    for (int idx = first_idx; idx >= 0 && idx < c->tree->count && c->count < c->max_count;
         idx = c->tree->nodes[idx].next_sibling) {
        const mcode_fs_node *n = &c->tree->nodes[idx];
        if (!n->is_dir && n->selected &&
            mcode_file_stat(c->workdir, n->rel_path, NULL, NULL, NULL)) {
            int nw = snprintf(c->paths[c->count], MCODE_PATH_MAX, "%s/%s", c->workdir, n->rel_path);
            if (nw > 0 && nw < MCODE_PATH_MAX) {
                if (idx == c->preferred_idx) c->start_idx = c->count;
                c->ptrs[c->count] = c->paths[c->count];
                c->count++;
            }
        }
        if (n->is_dir && n->expanded && n->first_child >= 0) {
            collect_visible_selected_files_rec(c, n->first_child, depth + 1);
        }
    }
}

static void close_tree_quick_preview(void) {
    if (s_test_quick_preview_fn) {
        cui_rect zr = { 0, 0, 0, 0 };
        (void)s_test_quick_preview_fn(false, NULL, 0, 0, zr, s_test_quick_preview_user);
        return;
    }
    void *native = cui_app_ui(NULL) ? cui_app_native_window(NULL) : NULL;
    const char *backend = cui_app_ui(NULL) ? cui_app_backend(NULL) : NULL;
    app_quick_preview_close(native, backend);
}

static bool step_tree_quick_preview(int delta) {
    if (s_test_quick_preview_fn) {
        cui_rect zr = { 0, 0, 0, 0 };
        return s_test_quick_preview_fn(true, NULL, 0, delta, zr, s_test_quick_preview_user);
    }
    return app_quick_preview_step(delta);
}

static void trigger_tree_quick_preview(const mcode_app *app, const char *workdir,
                                       int focused_idx, cui_rect src_rect, bool update_only) {
    if (!app || !workdir || !workdir[0] || app->file_tree.is_remote) return;
    int preferred = find_selected_file_for_quick_preview(&app->file_tree, focused_idx);
    if (preferred < 0) {
        if (update_only && focused_idx >= 0 && focused_idx < app->file_tree.count &&
            app->file_tree.nodes[focused_idx].selected &&
            app->file_tree.nodes[focused_idx].rel_path[0]) {
            char dir_path[MCODE_PATH_MAX];
            int nw = snprintf(dir_path, sizeof dir_path, "%s/%s",
                              workdir, app->file_tree.nodes[focused_idx].rel_path);
            if (nw > 0 && nw < (int)sizeof dir_path) {
                const char *ptr = dir_path;
                if (s_test_quick_preview_fn) {
                    (void)s_test_quick_preview_fn(true, &ptr, 1, 0, src_rect,
                                                  s_test_quick_preview_user);
                } else {
                    void *native = cui_app_ui(NULL) ? cui_app_native_window(NULL) : NULL;
                    const char *backend = cui_app_ui(NULL) ? cui_app_backend(NULL) : NULL;
                    app_quick_preview_update(native, backend, &ptr, 1, 0,
                                             src_rect.x, src_rect.y, src_rect.w, src_rect.h);
                }
            }
        }
        return;
    }

    enum { QP_MAX_ITEMS = 64 };
    char (*paths)[MCODE_PATH_MAX] = calloc(QP_MAX_ITEMS, sizeof *paths);
    const char **ptrs = calloc(QP_MAX_ITEMS, sizeof *ptrs);
    if (!paths || !ptrs) {
        free(paths);
        free(ptrs);
        return;
    }

    qp_collect_ctx c = {
        .tree = &app->file_tree,
        .workdir = workdir,
        .preferred_idx = preferred,
        .start_idx = 0,
        .paths = paths,
        .ptrs = ptrs,
        .count = 0,
        .max_count = QP_MAX_ITEMS,
    };
    collect_visible_selected_files_rec(&c, app->file_tree.first_root, 0);
    if (c.count > 0) {
        if (s_test_quick_preview_fn) {
            (void)s_test_quick_preview_fn(update_only, c.ptrs, c.count, c.start_idx,
                                          src_rect, s_test_quick_preview_user);
        } else {
            void *native = cui_app_ui(NULL) ? cui_app_native_window(NULL) : NULL;
            const char *backend = cui_app_ui(NULL) ? cui_app_backend(NULL) : NULL;
            if (update_only) {
                app_quick_preview_update(native, backend, c.ptrs, c.count, c.start_idx,
                                         src_rect.x, src_rect.y, src_rect.w, src_rect.h);
            } else {
                (void)app_quick_preview_toggle(native, backend, c.ptrs, c.count, c.start_idx,
                                               src_rect.x, src_rect.y, src_rect.w, src_rect.h);
            }
        }
    }
    free(paths);
    free(ptrs);
}

typedef struct {
    bool triggered;
    bool update;
    bool close;
    int focused_idx;
    cui_rect src_rect;
} tree_qp_action;

static void draw_file_tree_nodes(mcode_app *app, cui_ctx *ui,
                                 const char *workdir, int first_idx, int depth,
                                 bool *tree_focused, tree_qp_action *qp) {
    if (!app || depth > 48) return;
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);

    for (int idx = first_idx; idx >= 0 && idx < app->file_tree.count; ) {
        mcode_fs_node node = app->file_tree.nodes[idx];
        int next_sib = node.next_sibling;
        bool selected = node.selected;

        cui_push_id(ui, node.rel_path);
        cui_id row_id = cui_make_id(ui, "fs-row");
        cui_rect row_r = cui_get_rect(ui, row_id);
        bool hov = rect_contains(row_r, cui_mouse_pos(ui));

        /* Intercept Space before cui_card_begin so Space opens/closes native Quick Look instead of clicking the row. */
        if (qp && !app->file_tree.is_remote && quick_preview_available() &&
            cui_is_focused(ui, row_id) && !app->file_drag.row &&
            !mcode_ui_any_modal_open(app) && !app->file_ctx_open &&
            !cui_wants_keyboard(ui) && cui_shortcut(ui, 0, CUI_KEY_SPACE)) {
            if (find_selected_file_for_quick_preview(&app->file_tree, idx) >= 0) {
                cui_key_consume(ui, CUI_KEY_SPACE);
                cui_input_text_consume(ui);
                qp->triggered = true;
                qp->focused_idx = idx;
                qp->src_rect = row_r;
            } else if (quick_preview_is_visible()) {
                cui_key_consume(ui, CUI_KEY_SPACE);
                cui_input_text_consume(ui);
                qp->close = true;
            }
        }

        mcode_file_drag *drag = &app->file_drag;
        bool drop = drag->active && hov && node.is_dir && can_drop_files(&app->file_tree, idx);

        cui_color sel_tint = app_theme_has_accent(ui)
            ? cui_color_of(ui, CUI_COLOR_ACCENT)
            : cui_color_of(ui, CUI_COLOR_INFO);
        cui_color row_bg = selected
            ? cui_mix(mcode_ui_chrome_bg(ui), sel_tint,
                      hov ? (dark ? 0.27f : 0.19f) : (dark ? 0.21f : 0.14f))
            : (hov ? right_hover_bg(ui, dark ? 0.065f : 0.045f)
                   : CUI_RGBA(0x00000001u));

        if (drop) row_bg = cui_mix(right_sidebar_bg(ui), sel_tint, dark ? 0.38f : 0.26f);

        bool clicked = cui_card_begin(ui, &(cui_card_opts){
            .id = "fs-row",
            .dir = CUI_ROW,
            .align = CUI_ALIGN_CENTER,
            .width = CUI_FILL,
            .pad_x = 8,
            .pad_y = 3,
            .gap = 5,
            .hoverable = true,
            .border = -1.0f,
            .radius = 5.0f,
            .bg = row_bg,
        });
        /* CUI keeps the source pressed. Use the topmost clipped hit for the destination. */
        bool hit = cui_last_hovered(ui);
        if (drop && hit) drag->target = idx;
        if (hit && cui_mouse_clicked(ui, CUI_MOUSE_LEFT) && cui_is_focused(ui, row_id) &&
            !app->file_ctx_open && !app->file_ctx_swallow_left && !mcode_ui_any_modal_open(app)) {
            *drag = (mcode_file_drag){.row = row_id, .origin = cui_mouse_pos(ui),
                                      .click_mods = cui_key_mods(ui), .target = -2};
            snprintf(drag->source, sizeof drag->source, "%s", node.rel_path);
            snprintf(drag->workdir, sizeof drag->workdir, "%s", workdir);
        }
        if (tree_focused && cui_is_focused(ui, row_id)) {
            *tree_focused = true;
        }

        if (node.depth > 0) {
            cui_color guide = cui_alpha(fg, dark ? 0.08f : 0.07f);
            cui_row(ui, .gap = 0, .height = CUI_PX(16), .align = CUI_ALIGN_STRETCH) {
                for (int d = 0; d < node.depth; ++d) {
                    cui_box(ui, .width = CUI_PX(14), .height = CUI_FILL,
                            .pad_left = 5) {
                        cui_box(ui, .width = CUI_PX(1), .height = CUI_FILL, .bg = guide) {}
                    }
                }
            }
        }

        if (node.is_dir) {
            cui_box(ui, .width = CUI_PX(12), .height = CUI_PX(14),
                    .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                cui_icon(ui, node.expanded ? CUI_ICON_CHEVRON_DOWN : CUI_ICON_CHEVRON_RIGHT,
                         11.0f, cui_alpha(fg, node.git_ignored ? 0.30f : (hov ? 0.70f : 0.45f)));
            }
            cui_box(ui, .width = CUI_PX(16), .height = CUI_PX(16),
                    .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                cui_icon(ui, node.expanded ? CUI_ICON_FOLDER_OPEN : CUI_ICON_FOLDER,
                         13.5f, folder_icon_color(ui, node.name, node.git_ignored));
            }
        } else {
            cui_box(ui, .width = CUI_PX(12), .height = CUI_PX(14)) {}
            mcode_ui_draw_file_type_icon(ui, node.name, node.git_ignored);
        }

        cui_color name_col;
        if (node.git_ignored) {
            name_col = cui_alpha(cui_color_of(ui, CUI_COLOR_TEXT_MUTED), dark ? 0.72f : 0.78f);
        } else if (selected) {
            name_col = CUI_COLOR_FOREGROUND;
        } else if (!node.is_dir && node.git_status != 0) {
            name_col = color_for_git_status_char(ui, node.git_status);
        } else {
            name_col = cui_mix(fg, cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY), 0.22f);
        }

        bool is_deleted = (!node.is_dir && node.git_status == 'D');
        cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER, .clip = true) {
            draw_filename_text(ui, "fs-fname", "fs-fname-strike", node.name,
                               selected ? CUI_FONT_MEDIUM : CUI_FONT_BODY,
                               13.0f, name_col, is_deleted);
        }

        if (drop && hit) {
            cui_text(ui, "Move here", .font = CUI_FONT_MEDIUM, .size = 11.5f,
                     .color = CUI_COLOR_FOREGROUND, .nowrap = true);
        } else if (!node.is_dir && node.git_status != 0 && !node.git_ignored) {
            char st[2] = { node.git_status, '\0' };
            cui_text(ui, st, .font = CUI_FONT_MEDIUM, .size = 11.5f,
                     .color = color_for_git_status_char(ui, node.git_status),
                     .nowrap = true);
        } else if (node.is_dir && node.has_changed_descendant && !node.git_ignored) {
            cui_box(ui, .width = CUI_PX(5), .height = CUI_PX(5), .radius = 2.5f,
                    .bg = color_for_git_status_char(ui, 'M')) {}
        }

        cui_card_end(ui);

        bool rclick = cui_last_hovered(ui) && cui_mouse_clicked(ui, CUI_MOUSE_RIGHT);
        if (rclick) {
            if (!app->file_tree.nodes[idx].selected) {
                mcode_file_tree_select_only(&app->file_tree, idx);
            }
            cui_set_focus(ui, row_id);
            open_file_context_menu(app, ui, MCODE_FILE_CTX_TREE,
                                   idx, node.is_dir, node.expanded, false, false,
                                   false, false, workdir, node.rel_path);
        }

        if (clicked && !drag->active && !drag->cancelled &&
            (!drag->row || cui_mouse_released(ui, CUI_MOUSE_LEFT)) &&
            !app->file_ctx_open && !app->file_ctx_swallow_left) {
            if (cui_is_focused(ui, row_id) && cui_key_pressed(ui, CUI_KEY_ENTER)) {
                cui_key_consume(ui, CUI_KEY_ENTER);
            }
            int mods = cui_key_mods(ui) | drag->click_mods;
            bool mod_toggle = (mods & CUI_MOD_PRIMARY) != 0;
            bool mod_range = (mods & CUI_MOD_SHIFT) != 0;
            bool was_same_row = (strcmp(app->file_tree.anchor_path, node.rel_path) == 0);
            bool is_dblclick = cui_mouse_released(ui, CUI_MOUSE_LEFT) &&
                               cui_mouse_clicks(ui) == 2 && was_same_row;
            if (mod_range) {
                mcode_file_tree_select_range(&app->file_tree, idx, mod_toggle);
            } else if (mod_toggle) {
                mcode_file_tree_toggle_select(&app->file_tree, idx);
            } else {
                mcode_file_tree_select_only(&app->file_tree, idx);
                if (node.is_dir) {
                    mcode_ui_toggle_file_tree_node(app, idx);
                } else if (mcode_ui_open_file_preview(app, ui, workdir, node.rel_path) ==
                               MCODE_OPEN_FILE_UNPREVIEWABLE &&
                           is_dblclick && !app->file_tree.is_remote &&
                           workdir && workdir[0]) {
                    char full[MCODE_PATH_MAX + 512];
                    snprintf(full, sizeof full, "%s/%s", workdir, node.rel_path);
                    if (!open_external_url(full)) {
                        app_chrome_notify(app->chrome, ui,
                                          "Could not open file externally.",
                                          CUI_TONE_WARNING);
                    }
                }
            }
            if (qp && !app->file_tree.is_remote && quick_preview_is_visible()) {
                qp->update = true;
                qp->focused_idx = idx;
                qp->src_rect = row_r;
            }
        }

        cui_pop_id(ui);

        if (idx < app->file_tree.count &&
            app->file_tree.nodes[idx].is_dir &&
            app->file_tree.nodes[idx].expanded) {
            if (app->file_tree.nodes[idx].first_child >= 0) {
                draw_file_tree_nodes(app, ui, workdir,
                                     app->file_tree.nodes[idx].first_child, depth + 1,
                                     tree_focused, qp);
            } else if (!app->file_tree.nodes[idx].children_loaded && app->file_tree.is_remote) {
                cui_row(ui, .width = CUI_FILL, .pad_left = 8.0f + (float)(node.depth + 1) * 14.0f + 16.0f,
                        .pad_y = 3, .gap = 6, .align = CUI_ALIGN_CENTER) {
                    cui_spinner(ui, 11.0f);
                    cui_text(ui, "Loading...", .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                }
            }
        }

        idx = next_sib;
    }
}

static cui_id file_tree_row_id(cui_ctx *ui, const char *rel_path) {
    cui_push_id(ui, rel_path);
    cui_id id = cui_make_id(ui, "fs-row");
    cui_pop_id(ui);
    return id;
}

static void handle_file_tree_arrow_nav(mcode_app *app, cui_ctx *ui,
                                       const char *files_scroll_id,
                                       tree_qp_action *qp) {
    mcode_file_tree *tree = &app->file_tree;
    if (tree->count <= 0 || tree->first_root < 0) return;

    bool nav_down  = cui_key_pressed(ui, CUI_KEY_DOWN);
    bool nav_up    = cui_key_pressed(ui, CUI_KEY_UP);
    bool nav_right = cui_key_pressed(ui, CUI_KEY_RIGHT);
    bool nav_left  = cui_key_pressed(ui, CUI_KEY_LEFT);
    if (!nav_down && !nav_up && !nav_right && !nav_left) return;

    int mods = cui_key_mods(ui) & (CUI_MOD_SHIFT | CUI_MOD_CTRL | CUI_MOD_ALT | CUI_MOD_SUPER);
    bool vertical = (nav_down || nav_up) && (mods == 0 || mods == CUI_MOD_SHIFT);
    bool horiz = (nav_right || nav_left) && mods == 0;
    if (!vertical && !horiz) return;

    int *vis = malloc((size_t)tree->count * sizeof *vis);
    if (!vis) return;
    int vis_count = mcode_file_tree_collect_visible(tree, vis, tree->count);
    if (vis_count <= 0) {
        free(vis);
        return;
    }

    int focused_vis = -1;
    for (int i = 0; i < vis_count; ++i) {
        if (cui_is_focused(ui, file_tree_row_id(ui, tree->nodes[vis[i]].rel_path))) {
            focused_vis = i;
            break;
        }
    }

    int cur_idx = -1;
    int target_idx = -1;
    bool range_sel = false;

    if (focused_vis >= 0) {
        cur_idx = vis[focused_vis];
        if (vertical) {
            cui_key_consume(ui, nav_down ? CUI_KEY_DOWN : CUI_KEY_UP);
            int next_vis = nav_down
                ? (focused_vis + 1 < vis_count ? focused_vis + 1 : focused_vis)
                : (focused_vis > 0 ? focused_vis - 1 : 0);
            target_idx = vis[next_vis];
            range_sel = (mods == CUI_MOD_SHIFT);
        } else if (horiz && !tree->is_remote && quick_preview_is_visible() &&
                   step_tree_quick_preview(nav_right ? 1 : -1)) {
            cui_key_consume(ui, nav_right ? CUI_KEY_RIGHT : CUI_KEY_LEFT);
        } else if (nav_right) {
            cui_key_consume(ui, CUI_KEY_RIGHT);
            if (tree->nodes[cur_idx].is_dir) {
                if (!tree->nodes[cur_idx].expanded) {
                    mcode_ui_toggle_file_tree_node(app, cur_idx);
                    if (cur_idx < tree->count) {
                        mcode_file_tree_select_only(tree, cur_idx);
                        cui_set_focus(ui, file_tree_row_id(ui, tree->nodes[cur_idx].rel_path));
                    }
                } else if (tree->nodes[cur_idx].first_child >= 0 &&
                           tree->nodes[cur_idx].first_child < tree->count) {
                    target_idx = tree->nodes[cur_idx].first_child;
                }
            }
        } else if (nav_left) {
            cui_key_consume(ui, CUI_KEY_LEFT);
            if (tree->nodes[cur_idx].is_dir && tree->nodes[cur_idx].expanded) {
                mcode_ui_toggle_file_tree_node(app, cur_idx);
                if (cur_idx < tree->count) {
                    mcode_file_tree_select_only(tree, cur_idx);
                    cui_set_focus(ui, file_tree_row_id(ui, tree->nodes[cur_idx].rel_path));
                }
            } else if (tree->nodes[cur_idx].parent_idx >= 0 &&
                       tree->nodes[cur_idx].parent_idx < tree->count) {
                target_idx = tree->nodes[cur_idx].parent_idx;
            }
        }
    } else if (nav_down && mods == 0 && cui_is_focused(ui, cui_make_id(ui, "exp-proj-hdr"))) {
        cui_key_consume(ui, CUI_KEY_DOWN);
        target_idx = vis[0];
    }

    if (target_idx >= 0 && target_idx < tree->count) {
        if (range_sel) {
            if (!tree->anchor_path[0] && cur_idx >= 0 && cur_idx < tree->count) {
                snprintf(tree->anchor_path, sizeof tree->anchor_path, "%s",
                         tree->nodes[cur_idx].rel_path);
            }
            mcode_file_tree_select_range(tree, target_idx, false);
        } else {
            mcode_file_tree_select_only(tree, target_idx);
        }

        cui_id target_id = file_tree_row_id(ui, tree->nodes[target_idx].rel_path);
        cui_set_focus(ui, target_id);

        cui_rect view_r = cui_get_rect(ui, cui_make_id(ui, files_scroll_id));
        cui_rect list_r = cui_get_rect(ui, cui_make_id(ui, "exp-files-list"));
        cui_rect row_r = cui_get_rect(ui, target_id);
        if (view_r.h > 0.0f && list_r.h > 0.0f && row_r.h > 0.0f) {
            float row_top = row_r.y - list_r.y;
            float row_bot = row_top + row_r.h;
            if (row_r.y < view_r.y) {
                cui_scroll_jump(ui, files_scroll_id, fmaxf(0.0f, floorf(row_top - 2.0f)));
            } else if (row_r.y + row_r.h > view_r.y + view_r.h) {
                cui_scroll_jump(ui, files_scroll_id, fmaxf(0.0f, ceilf(row_bot - view_r.h + 4.0f)));
            }
        }

        if (qp && !tree->is_remote && quick_preview_is_visible()) {
            qp->update = true;
            qp->focused_idx = target_idx;
            qp->src_rect = row_r;
        }
    }

    free(vis);
}

static void draw_files_tree_body(mcode_app *app, cui_ctx *ui, const char *workdir) {
    cui_color bg = right_sidebar_bg(ui);
    if (app->file_tree.first_root < 0) {
        if (mcode_remote_ws_is_set(&app->git_remote) &&
            app->git_remote_loading && !app->git_remote_loaded) {
            cui_row(ui, .width = CUI_FILL, .pad_x = 16, .pad_y = 12, .gap = 8,
                    .align = CUI_ALIGN_CENTER) {
                cui_spinner(ui, 13.0f);
                cui_text(ui, "Loading remote files...", .size = 12.5f,
                         .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
            }
            return;
        }
        cui_column(ui, .width = CUI_FILL, .pad_x = 16, .pad_y = 10) {
            cui_text(ui, "Empty folder", .size = 13.0f, .color = CUI_COLOR_TEXT_MUTED);
        }
        return;
    }

    const float bottom_pad = 28;
    bool tree_focused = false;
    bool empty_clicked = false;
    tree_qp_action qp = { .focused_idx = -1 };
    char files_scroll_id[48];
    mcode_ui_ws_scroll_id(app, "exp-files-scroll", files_scroll_id, sizeof files_scroll_id);
    cui_box(ui, .dir = CUI_STACK, .width = CUI_FILL, .height = CUI_FILL) {
        /* Hit-tested backdrop behind the scroll area: rows, scrollbar, and overlays sit above it. */
        cui_canvas_state empty_bg = cui_canvas_ex(ui, "exp-files-empty", CUI_FILL, CUI_FILL,
                                                  NULL, NULL, 0, NULL);
        if (app->file_drag.active && !empty_bg.covered) {
            cui_rect list = cui_get_rect(ui, cui_make_id(ui, "exp-files-list"));
            cui_vec2 mp = cui_mouse_pos(ui);
            if (cui_last_hovered(ui) && mp.y >= list.y + list.h - bottom_pad &&
                can_drop_files(&app->file_tree, -1)) {
                app->file_drag.target = -1;
            }
            if (rect_contains(empty_bg.rect, mp) && cui_mouse_down(ui, CUI_MOUSE_LEFT)) {
                float offset = empty_bg.rect.y - list.y;
                if (mp.y < empty_bg.rect.y + 16)
                    cui_scroll_to(ui, files_scroll_id, offset - 22);
                else if (mp.y > empty_bg.rect.y + empty_bg.rect.h - 16)
                    cui_scroll_to(ui, files_scroll_id, offset + 22);
            }
        }
        if (empty_bg.covered) {
            app->file_drag.active = false;
            if (app->file_drag.row) app->file_drag.cancelled = true;
        }
        if (empty_bg.hovered && !empty_bg.covered && cui_mouse_clicked(ui, CUI_MOUSE_LEFT)) {
            empty_clicked = true;
        }
        /* Handle arrow navigation before rendering rows so selection, focus, and scroll update this frame. */
        if (!empty_bg.covered && !app->file_drag.row && !mcode_ui_any_modal_open(app) &&
            !app->file_ctx_open && !cui_wants_keyboard(ui)) {
            handle_file_tree_arrow_nav(app, ui, files_scroll_id, &qp);
        }
        cui_scroll(ui, .id = files_scroll_id, .width = CUI_FILL, .height = CUI_FILL,
                   .gap = 0, .fade_edges = true, .fade_color = bg) {
            cui_column(ui, .id = "exp-files-list", .width = CUI_FILL, .pad_left = 4, .pad_right = 10,
                       .pad_top = 2, .pad_bottom = bottom_pad, .gap = 1) {
                draw_file_tree_nodes(app, ui, workdir, app->file_tree.first_root, 0,
                                     &tree_focused, &qp);
            }
        }
    }

    if (qp.close) {
        close_tree_quick_preview();
    } else if (qp.triggered) {
        trigger_tree_quick_preview(app, workdir, qp.focused_idx, qp.src_rect, false);
    } else if (qp.update) {
        trigger_tree_quick_preview(app, workdir, qp.focused_idx, qp.src_rect, true);
    }

    if (empty_clicked && !app->file_ctx_open && !app->file_ctx_swallow_left &&
        !mcode_ui_any_modal_open(app) &&
        !(cui_key_mods(ui) & (CUI_MOD_PRIMARY | CUI_MOD_SHIFT))) {
        mcode_file_tree_clear_selection(&app->file_tree);
    }

    if (app->file_drag.active) {
        int target = app->file_drag.target;
        cui_set_cursor(ui, target >= -1 ? CUI_CURSOR_MOVE : CUI_CURSOR_NOT_ALLOWED);
        /* Only mutate the tree once the recursive traversal and scroll have ended. */
        if (target >= -1 && cui_mouse_released(ui, CUI_MOUSE_LEFT)) {
            move_selected_files(app, ui, workdir, target);
        }
    }

    if (tree_focused && !app->file_drag.row && !mcode_ui_any_modal_open(app) && !app->file_ctx_open &&
        !cui_wants_keyboard(ui)) {
        int cur_sel = mcode_file_tree_selected_count(&app->file_tree);
        if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_A)) {
            mcode_file_tree_select_all_visible(&app->file_tree);
            cui_key_consume(ui, CUI_KEY_A);
        } else if (!app->file_tree.is_remote && quick_preview_is_visible() &&
                   cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
            close_tree_quick_preview();
            cui_key_consume(ui, CUI_KEY_ESCAPE);
        } else if (cur_sel > 0 && cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
            mcode_file_tree_clear_selection(&app->file_tree);
            cui_key_consume(ui, CUI_KEY_ESCAPE);
        } else if (cur_sel > 0 && workdir && workdir[0] &&
                   (cui_shortcut(ui, 0, CUI_KEY_DELETE) ||
                    cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_BACKSPACE))) {
            if (cui_key_pressed(ui, CUI_KEY_DELETE)) cui_key_consume(ui, CUI_KEY_DELETE);
            if (cui_key_pressed(ui, CUI_KEY_BACKSPACE)) cui_key_consume(ui, CUI_KEY_BACKSPACE);
            delete_selected_file_tree_items(app, ui, workdir, NULL);
        }
    }
}

/* ---- Right Sidebar (VS Code-style Changes + Project Files Tree + Search Tab) ---- */

static void run_project_search_now(mcode_app *app, const char *root, bool is_git,
                                   const mcode_remote_ws_ref *rem) {
    if (!app || !root || !root[0] || !app->project_search_query[0]) return;
    mcode_search_opts opts = {
        .case_sensitive = app->project_search_case,
        .use_regex = app->project_search_regex,
        .include_glob = app->project_search_include,
        .exclude_glob = app->project_search_exclude,
    };
    app->project_search_err[0] = '\0';
    app->project_search_selected = -1;
    app->project_search_last_case = app->project_search_case;
    app->project_search_last_regex = app->project_search_regex;
    snprintf(app->project_search_root, sizeof app->project_search_root, "%s", root);
    if (rem && mcode_remote_ws_is_set(rem)) {
        app->project_search_remote = *rem;
        if (mcode_ui_remote_ws_is_ready(app, rem) &&
            mcode_remote_fs_search(app->remote, rem, app->project_search_query, &opts,
                                   app->project_search_req, sizeof app->project_search_req)) {
            app->project_search_loading = true;
        } else {
            snprintf(app->project_search_err, sizeof app->project_search_err,
                     "Remote machine is not connected.");
        }
        return;
    }
    int n = mcode_project_search_text_ex(
        root, is_git, app->project_search_query, &opts,
        app->project_search_hits, MCODE_MAX_SEARCH_HITS,
        app->project_search_err, sizeof app->project_search_err);
    app->project_search_hit_count = n < 0 ? 0 : n;
    snprintf(app->project_search_last_query, sizeof app->project_search_last_query,
             "%s", app->project_search_query);
}

static void open_project_search_hit(mcode_app *app, cui_ctx *ui, const char *root,
                                    const mcode_remote_ws_ref *rem, int idx, cui_id keep_focus) {
    if (!app || !root || !root[0] || idx < 0 || idx >= app->project_search_hit_count) return;
    app->project_search_selected = idx;
    app->project_search_scroll_pending = true;
    /* Keep Search tab focus after cui_code_editor_goto() centers the target line. */
    app->project_search_restore_focus = keep_focus;
    const mcode_search_hit *h = &app->project_search_hits[idx];
    mcode_ui_open_file_at_line_ex(app, ui, root, rem, h->rel_path, h->line);
}

static bool draw_search_toggle_btn(cui_ctx *ui, const char *id,
                                   const char *icon_or_label, bool is_icon,
                                   bool active, bool hov, const char *tooltip) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color accent = app_theme_has_accent(ui)
        ? cui_color_of(ui, CUI_COLOR_ACCENT)
        : cui_color_of(ui, CUI_COLOR_INFO);
    cui_color bg = active
        ? cui_mix(right_sidebar_bg(ui), accent, dark ? 0.28f : 0.16f)
        : (hov ? right_hover_bg(ui, dark ? 0.12f : 0.08f) : CUI_RGBA(0x00000001u));
    cui_color bdr = active ? cui_alpha(accent, dark ? 0.55f : 0.40f) : CUI_RGBA(0x00000001u);
    cui_color fg = active
        ? CUI_COLOR_FOREGROUND
        : (hov ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_MUTED);
    cui_card_opts opts = {
        .id = id,
        .width = is_icon ? CUI_PX(22) : CUI_FIT,
        .height = CUI_PX(22),
        .pad_x = is_icon ? 1 : 6,
        .pad_y = 1,
        .dir = CUI_ROW,
        .align = CUI_ALIGN_CENTER,
        .hoverable = true,
        .border = active ? 1.0f : -1.0f,
        .border_color = bdr,
        .radius = 5.0f,
        .bg = bg,
    };
    bool clk = cui_card_begin(ui, &opts);
    if (is_icon) {
        cui_box(ui, .width = CUI_FILL, .height = CUI_FILL,
                .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
            cui_icon(ui, icon_or_label, 11.5f, fg);
        }
    } else {
        cui_text(ui, icon_or_label, .font = CUI_FONT_MONO, .size = 11.0f,
                 .color = fg, .nowrap = true);
    }
    cui_card_end(ui);
    if (tooltip) cui_tooltip(ui, tooltip);
    return clk;
}

static void draw_right_sidebar_tabs(mcode_app *app, cui_ctx *ui) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    bool hover_blocked = mcode_ui_any_modal_open(app) || app->file_ctx_open;
    cui_vec2 mp = cui_mouse_pos(ui);

    bool search_open = app->project_search_open;
    bool emu_open = app->emulator_open;
    bool ios_open = app->ios_open;
    bool ios_active = ios_open && app->ios_active;
    bool emu_active = emu_open && app->emulator_active && !ios_active;
    bool search_active = search_open && app->project_search_active && !emu_active && !ios_active;
    bool files_active = !search_active && !emu_active && !ios_active;
    int extra_tabs = (search_open ? 1 : 0) + (emu_open ? 1 : 0) + (ios_open ? 1 : 0);
    bool compact = extra_tabs >= 2;
    float tab_px = compact ? 5.0f : 7.0f;
    float tab_gap = compact ? 4.0f : 5.0f;
    cui_color act_bdr = dark ? cui_color_of(ui, CUI_COLOR_BORDER) : cui_alpha(fg, 0.12f);

    cui_row(ui, .id = "rs-tab-bar", .width = CUI_FILL, .height = CUI_PX(36),
            .pad_left = 8, .pad_right = 8, .gap = 4, .align = CUI_ALIGN_CENTER) {
        /* Files (Changes & Explorer) tab */
        cui_id ft_id = cui_make_id(ui, "rs-tab-files");
        bool ft_hov = !hover_blocked && rect_contains(cui_get_rect(ui, ft_id), mp);
        bool ft_clk = cui_card_begin(ui, &(cui_card_opts){
            .id = "rs-tab-files",
            .dir = CUI_ROW,
            .align = CUI_ALIGN_CENTER,
            .pad_x = compact ? 6 : 8,
            .pad_y = 4,
            .gap = tab_gap,
            .hoverable = true,
            .radius = 6.0f,
            .border = files_active ? 1.0f : -1.0f,
            .border_color = act_bdr,
            .bg = files_active
                ? cui_color_of(ui, CUI_COLOR_SURFACE)
                : (ft_hov ? right_hover_bg(ui, dark ? 0.08f : 0.05f) : CUI_RGBA(0x00000001u)),
        });
        cui_icon(ui, CUI_ICON_FOLDER, 12.0f,
                 files_active ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_MUTED);
        cui_text(ui, "Files",
                 .font = files_active ? CUI_FONT_MEDIUM : CUI_FONT_BODY,
                 .size = 12.0f,
                 .color = files_active ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_SECONDARY,
                 .nowrap = true);
        cui_card_end(ui);
        if (ft_clk && !hover_blocked) {
            app->project_search_active = false;
            app->emulator_active = false;
            app->ios_active = false;
            app->project_search_restore_focus = 0;
        }

        /* Closeable Search tab */
        if (search_open) {
            cui_id st_id = cui_make_id(ui, "rs-tab-search");
            cui_id sx_id = cui_make_id(ui, "rs-tab-search-x");
            bool st_hov = !hover_blocked && rect_contains(cui_get_rect(ui, st_id), mp);
            bool sx_hov = !hover_blocked && rect_contains(cui_get_rect(ui, sx_id), mp);
            bool close_search = false;
            cui_row(ui, .gap = 0, .radius = 6.0f, .align = CUI_ALIGN_CENTER,
                    .border = search_active ? 1.0f : 0.0f,
                    .border_color = act_bdr,
                    .bg = search_active
                        ? cui_color_of(ui, CUI_COLOR_SURFACE)
                        : ((st_hov || sx_hov) ? right_hover_bg(ui, dark ? 0.08f : 0.05f)
                                              : CUI_RGBA(0x00000001u))) {
                bool st_clk = cui_card_begin(ui, &(cui_card_opts){
                    .id = "rs-tab-search",
                    .dir = CUI_ROW,
                    .align = CUI_ALIGN_CENTER,
                    .pad_x = tab_px,
                    .pad_y = 4,
                    .gap = tab_gap,
                    .hoverable = true,
                    .border = -1.0f,
                    .radius = 6.0f,
                    .bg = CUI_RGBA(0x00000001u),
                });
                bool st_hot = cui_last_hovered(ui);
                cui_icon(ui, CUI_ICON_SEARCH, 12.0f,
                         search_active ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_MUTED);
                cui_text(ui, "Search",
                         .font = search_active ? CUI_FONT_MEDIUM : CUI_FONT_BODY,
                         .size = 12.0f,
                         .color = search_active ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_SECONDARY,
                         .nowrap = true);
                cui_card_end(ui);
                if (st_clk && !hover_blocked) {
                    app->project_search_active = true;
                    app->emulator_active = false;
                    app->ios_active = false;
                    app->project_search_want_focus = true;
                }
                if (draw_mini_icon_btn(ui, "rs-tab-search-x", CUI_ICON_X, 20.0f, 11.0f, 4.0f,
                                       sx_hov, right_hover_bg(ui, dark ? 0.14f : 0.10f),
                                       CUI_COLOR_FOREGROUND, hover_blocked ? NULL : "Close Search Tab") &&
                    !hover_blocked) {
                    close_search = true;
                }
                if (!hover_blocked && (st_hot || cui_last_hovered(ui)) &&
                    cui_mouse_clicked(ui, CUI_MOUSE_MIDDLE)) {
                    close_search = true;
                }
            }
            if (close_search) {
                app->project_search_open = false;
                app->project_search_active = false;
                app->project_search_confirm_replace = false;
                app->project_search_restore_focus = 0;
            }
        }

        /* Closeable Android Emulator tab */
        if (emu_open) {
            cui_id et_id = cui_make_id(ui, "rs-tab-android");
            cui_id ex_id = cui_make_id(ui, "rs-tab-android-x");
            bool et_hov = !hover_blocked && rect_contains(cui_get_rect(ui, et_id), mp);
            bool ex_hov = !hover_blocked && rect_contains(cui_get_rect(ui, ex_id), mp);
            bool close_emu = false;
            bool emu_live = mcode_ui_android_is_connected(app);
            cui_row(ui, .gap = 0, .radius = 6.0f, .align = CUI_ALIGN_CENTER,
                    .border = emu_active ? 1.0f : 0.0f,
                    .border_color = act_bdr,
                    .bg = emu_active
                        ? cui_color_of(ui, CUI_COLOR_SURFACE)
                        : ((et_hov || ex_hov) ? right_hover_bg(ui, dark ? 0.08f : 0.05f)
                                              : CUI_RGBA(0x00000001u))) {
                bool et_clk = cui_card_begin(ui, &(cui_card_opts){
                    .id = "rs-tab-android",
                    .dir = CUI_ROW,
                    .align = CUI_ALIGN_CENTER,
                    .pad_x = tab_px,
                    .pad_y = 4,
                    .gap = tab_gap,
                    .hoverable = true,
                    .border = -1.0f,
                    .radius = 6.0f,
                    .bg = CUI_RGBA(0x00000001u),
                });
                bool et_hot = cui_last_hovered(ui);
                mcode_ui_draw_smartphone_icon(ui, "rs-tab-android-ic", 13.0f,
                                              emu_live ? CUI_COLOR_SUCCESS
                                                       : (emu_active ? CUI_COLOR_FOREGROUND
                                                                     : CUI_COLOR_TEXT_MUTED));
                cui_text(ui, "Android",
                         .font = emu_active ? CUI_FONT_MEDIUM : CUI_FONT_BODY,
                         .size = 12.0f,
                         .color = emu_active ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_SECONDARY,
                         .nowrap = true);
                cui_card_end(ui);
                if (et_clk && !hover_blocked && !app->emulator_active) {
                    mcode_ui_open_android_emulator(app, ui);
                }
                if (draw_mini_icon_btn(ui, "rs-tab-android-x", CUI_ICON_X, 20.0f, 11.0f, 4.0f,
                                       ex_hov, right_hover_bg(ui, dark ? 0.14f : 0.10f),
                                       CUI_COLOR_FOREGROUND, hover_blocked ? NULL : "Close Android Tab") &&
                    !hover_blocked) {
                    close_emu = true;
                }
                if (!hover_blocked && (et_hot || cui_last_hovered(ui)) &&
                    cui_mouse_clicked(ui, CUI_MOUSE_MIDDLE)) {
                    close_emu = true;
                }
            }
            if (close_emu) {
                mcode_ui_close_android_emulator(app, ui);
            }
        }

        /* Closeable iOS Simulator tab (macOS) */
        if (ios_open) {
            cui_id it_id = cui_make_id(ui, "rs-tab-ios");
            cui_id ix_id = cui_make_id(ui, "rs-tab-ios-x");
            bool it_hov = !hover_blocked && rect_contains(cui_get_rect(ui, it_id), mp);
            bool ix_hov = !hover_blocked && rect_contains(cui_get_rect(ui, ix_id), mp);
            bool close_ios = false;
            bool ios_live = mcode_ui_ios_is_connected(app);
            cui_row(ui, .gap = 0, .radius = 6.0f, .align = CUI_ALIGN_CENTER,
                    .border = ios_active ? 1.0f : 0.0f,
                    .border_color = act_bdr,
                    .bg = ios_active
                        ? cui_color_of(ui, CUI_COLOR_SURFACE)
                        : ((it_hov || ix_hov) ? right_hover_bg(ui, dark ? 0.08f : 0.05f)
                                              : CUI_RGBA(0x00000001u))) {
                bool it_clk = cui_card_begin(ui, &(cui_card_opts){
                    .id = "rs-tab-ios",
                    .dir = CUI_ROW,
                    .align = CUI_ALIGN_CENTER,
                    .pad_x = tab_px,
                    .pad_y = 4,
                    .gap = tab_gap,
                    .hoverable = true,
                    .border = -1.0f,
                    .radius = 6.0f,
                    .bg = CUI_RGBA(0x00000001u),
                });
                bool it_hot = cui_last_hovered(ui);
                mcode_ui_draw_smartphone_icon(ui, "rs-tab-ios-ic", 13.0f,
                                              ios_live ? CUI_COLOR_SUCCESS
                                                       : (ios_active ? CUI_COLOR_FOREGROUND
                                                                     : CUI_COLOR_TEXT_MUTED));
                cui_text(ui, "iOS",
                         .font = ios_active ? CUI_FONT_MEDIUM : CUI_FONT_BODY,
                         .size = 12.0f,
                         .color = ios_active ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_SECONDARY,
                         .nowrap = true);
                cui_card_end(ui);
                if (it_clk && !hover_blocked && !app->ios_active) {
                    mcode_ui_open_ios_simulator(app, ui);
                }
                if (draw_mini_icon_btn(ui, "rs-tab-ios-x", CUI_ICON_X, 20.0f, 11.0f, 4.0f,
                                       ix_hov, right_hover_bg(ui, dark ? 0.14f : 0.10f),
                                       CUI_COLOR_FOREGROUND, hover_blocked ? NULL : "Close iOS Tab") &&
                    !hover_blocked) {
                    close_ios = true;
                }
                if (!hover_blocked && (it_hot || cui_last_hovered(ui)) &&
                    cui_mouse_clicked(ui, CUI_MOUSE_MIDDLE)) {
                    close_ios = true;
                }
            }
            if (close_ios) {
                mcode_ui_close_ios_simulator(app, ui);
            }
        }
    }
}

static void draw_right_sidebar_search(mcode_app *app, cui_ctx *ui, const char *root,
                                      bool is_git, const mcode_remote_ws_ref *rem) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    bool ps_is_rem = rem && mcode_remote_ws_is_set(rem);
    bool hover_blocked = mcode_ui_any_modal_open(app) || app->file_ctx_open;
    cui_vec2 mp = cui_mouse_pos(ui);
    cui_color bg = right_sidebar_bg(ui);
    cui_color inp_bg = mcode_ui_chrome_input_bg(ui);
    cui_color inp_bdr = cui_color_of(ui, CUI_COLOR_BORDER);

    if (strcmp(app->project_search_root, root) != 0 ||
        !mcode_remote_ws_eq(&app->project_search_remote, rem)) {
        snprintf(app->project_search_root, sizeof app->project_search_root, "%s", root);
        if (rem) app->project_search_remote = *rem;
        else memset(&app->project_search_remote, 0, sizeof app->project_search_remote);
        app->project_search_include[0] = '\0';
        app->project_search_exclude[0] = '\0';
        app->project_search_hit_count = 0;
        app->project_search_selected = -1;
        app->project_search_last_query[0] = '\0';
        app->project_search_err[0] = '\0';
        app->project_search_status[0] = '\0';
        app->project_search_confirm_replace = false;
        app->project_search_loading = false;
        app->project_search_req[0] = '\0';
    }

    /* Capture focus & Escape before text inputs clear ui->focus on Escape. */
    cui_id q_pre_id = cui_make_id(ui, "ps-query");
    cui_id r_pre_id = cui_make_id(ui, "ps-replace");
    cui_id i_pre_id = cui_make_id(ui, "ps-include");
    cui_id e_pre_id = cui_make_id(ui, "ps-exclude");
    bool q_was_focused = cui_is_focused(ui, q_pre_id);
    bool input_was_focused = q_was_focused || cui_is_focused(ui, r_pre_id) ||
                             cui_is_focused(ui, i_pre_id) || cui_is_focused(ui, e_pre_id);
    bool esc_pressed = !mcode_ui_any_modal_open(app) && !app->file_ctx_open &&
                       cui_key_pressed(ui, CUI_KEY_ESCAPE);
    bool ctrl_focused = false;
    cui_id nav_focus_id = q_was_focused ? q_pre_id : 0;
    int nav_step = 0;

    bool show_replace = app->project_search_show_replace ||
                        app->project_search_replace[0] != '\0' ||
                        app->project_search_confirm_replace;
    bool has_filters = app->project_search_include[0] != '\0' ||
                       app->project_search_exclude[0] != '\0';
    bool show_filters = app->project_search_show_filters || has_filters;

    bool q_empty = !app->project_search_query[0];
    bool run_now = false;
    bool inputs_changed = false;

    cui_column(ui, .id = "rs-search-panel", .width = CUI_FILL, .height = CUI_FILL,
               .bg = bg, .gap = 0) {
        cui_column(ui, .width = CUI_FILL, .pad_left = 8, .pad_right = 8,
                   .pad_top = 8, .pad_bottom = 6, .gap = 6) {
            /* Row 1: Search query input */
            int fl = cui_search(ui, "ps-query", app->project_search_query,
                                sizeof app->project_search_query,
                                .placeholder = "Search in files...",
                                .size = CUI_SIZE_SM, .width = CUI_FILL,
                                .bg = inp_bg, .border_color = inp_bdr);
            cui_id qid = cui_last_id(ui);
            if (app->project_search_want_focus && qid != 0) {
                cui_set_focus(ui, qid);
                cui_request_redraw(ui);
                app->project_search_want_focus = false;
            }
            q_empty = !app->project_search_query[0];
            if ((fl & CUI_CHANGED) != 0) inputs_changed = true;
            if ((fl & CUI_SUBMITTED) != 0 && !q_empty) run_now = true;

            /* Row 2: Case / Regex / Replace / Filters toggles + Search button */
            cui_row(ui, .width = CUI_FILL, .gap = 4, .align = CUI_ALIGN_CENTER) {
                bool case_hov = !hover_blocked &&
                                rect_contains(cui_get_rect(ui, cui_make_id(ui, "ps-case")), mp);
                bool regex_hov = !hover_blocked &&
                                 rect_contains(cui_get_rect(ui, cui_make_id(ui, "ps-regex")), mp);
                bool repl_hov = !hover_blocked &&
                                rect_contains(cui_get_rect(ui, cui_make_id(ui, "ps-toggle-replace")), mp);
                bool filt_hov = !hover_blocked &&
                                rect_contains(cui_get_rect(ui, cui_make_id(ui, "ps-toggle-filters")), mp);
                bool case_ch = false;
                bool regex_ch = false;
                if (draw_search_toggle_btn(ui, "ps-case", "Aa", false,
                                           app->project_search_case, case_hov, "Match Case")) {
                    app->project_search_case = !app->project_search_case;
                    case_ch = true;
                }
                if (cui_is_focused(ui, cui_last_id(ui))) ctrl_focused = true;
                if (draw_search_toggle_btn(ui, "ps-regex", ".*", false,
                                           app->project_search_regex, regex_hov, "Use Regular Expression")) {
                    app->project_search_regex = !app->project_search_regex;
                    regex_ch = true;
                }
                if (cui_is_focused(ui, cui_last_id(ui))) ctrl_focused = true;
                if (draw_search_toggle_btn(ui, "ps-toggle-replace", CUI_ICON_REPEAT, true,
                                           show_replace, repl_hov, "Toggle Replace")) {
                    app->project_search_show_replace = !show_replace;
                    if (!app->project_search_show_replace) {
                        app->project_search_replace[0] = '\0';
                        app->project_search_confirm_replace = false;
                    }
                    show_replace = app->project_search_show_replace;
                }
                if (cui_is_focused(ui, cui_last_id(ui))) ctrl_focused = true;
                if (draw_search_toggle_btn(ui, "ps-toggle-filters", CUI_ICON_FILTER, true,
                                           show_filters, filt_hov, "Files to Include / Exclude")) {
                    app->project_search_show_filters = !show_filters;
                    show_filters = app->project_search_show_filters || has_filters;
                }
                if (cui_is_focused(ui, cui_last_id(ui))) ctrl_focused = true;

                cui_spacer(ui);

                if (case_ch || regex_ch) inputs_changed = true;
                if (((case_ch || regex_ch) && !q_empty) ||
                    cui_button(ui, "Search",
                               .variant = q_empty ? CUI_BUTTON_SECONDARY : CUI_BUTTON_PRIMARY,
                               .size = CUI_SIZE_SM, .disabled = q_empty)) {
                    run_now = true;
                }
                if (cui_is_focused(ui, cui_last_id(ui))) ctrl_focused = true;
            }

            /* Optional Replace row */
            if (show_replace) {
                cui_row(ui, .width = CUI_FILL, .gap = 4, .align = CUI_ALIGN_CENTER) {
                    int rfl = cui_input(ui, "ps-replace", app->project_search_replace,
                                        sizeof app->project_search_replace,
                                        .placeholder = app->project_search_regex
                                            ? "Replace ($1, $&)..."
                                            : "Replace with...",
                                        .size = CUI_SIZE_SM, .width = CUI_FILL,
                                        .clearable = true,
                                        .bg = inp_bg, .border_color = inp_bdr);
                    if ((rfl & CUI_CHANGED) != 0) inputs_changed = true;
                    bool req_replace = cui_button(ui, "Replace All",
                                                  .variant = CUI_BUTTON_SECONDARY,
                                                  .size = CUI_SIZE_SM,
                                                  .disabled = q_empty || !root[0]);
                    if (cui_is_focused(ui, cui_last_id(ui))) ctrl_focused = true;
                    if (req_replace && root[0] && !q_empty) {
                        app->project_search_status[0] = '\0';
                        if (ps_is_rem) {
                            app->project_search_confirm_replace = true;
                        } else {
                            run_project_search_now(app, root, is_git, rem);
                            app->project_search_confirm_replace =
                                (app->project_search_err[0] == '\0' && app->project_search_hit_count > 0);
                        }
                    }
                }
            }

            /* Optional Include / Exclude glob filters */
            if (show_filters) {
                int ifl = cui_input(ui, "ps-include", app->project_search_include,
                                    sizeof app->project_search_include,
                                    .placeholder = "Include globs (e.g. *.c, src/**)",
                                    .size = CUI_SIZE_SM, .width = CUI_FILL,
                                    .clearable = true,
                                    .bg = inp_bg, .border_color = inp_bdr);
                int efl = cui_input(ui, "ps-exclude", app->project_search_exclude,
                                    sizeof app->project_search_exclude,
                                    .placeholder = "Exclude globs (e.g. tests/*, *.md)",
                                    .size = CUI_SIZE_SM, .width = CUI_FILL,
                                    .clearable = true,
                                    .bg = inp_bg, .border_color = inp_bdr);
                if (((ifl | efl) & CUI_CHANGED) != 0) inputs_changed = true;
                if (((ifl | efl) & CUI_SUBMITTED) != 0 && !q_empty) run_now = true;
            }

            if (inputs_changed) {
                app->project_search_confirm_replace = false;
                app->project_search_status[0] = '\0';
            }
            if (run_now && root[0] && !q_empty) {
                app->project_search_confirm_replace = false;
                app->project_search_status[0] = '\0';
                run_project_search_now(app, root, is_git, rem);
            }

            /* Inline Replace All confirmation */
            if (app->project_search_confirm_replace && root[0] && !q_empty) {
                cui_column(ui, .width = CUI_FILL, .pad_x = 8, .pad_y = 7, .gap = 6,
                           .radius = 6.0f, .bg = CUI_COLOR_SURFACE,
                           .border = 1.0f, .border_color = CUI_COLOR_WARNING) {
                    cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_START) {
                        cui_icon(ui, CUI_ICON_TRIANGLE_ALERT, 13.0f, CUI_COLOR_WARNING);
                        char cmsg[256];
                        snprintf(cmsg, sizeof cmsg,
                                 "Replace all matches of \"%s\" with \"%s\"?",
                                 app->project_search_query, app->project_search_replace);
                        cui_text(ui, cmsg, .size = 11.5f, .color = CUI_COLOR_FOREGROUND,
                                 .width = CUI_FILL);
                    }
                    cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                        if (cui_button(ui, "Confirm Replace",
                                       .variant = CUI_BUTTON_DANGER, .size = CUI_SIZE_SM)) {
                            mcode_search_opts opts = {
                                .case_sensitive = app->project_search_case,
                                .use_regex = app->project_search_regex,
                                .include_glob = app->project_search_include,
                                .exclude_glob = app->project_search_exclude,
                            };
                            mcode_replace_result rres;
                            app->project_search_err[0] = '\0';
                            app->project_search_confirm_replace = false;
                            if (ps_is_rem) {
                                if (mcode_ui_remote_ws_is_ready(app, rem) &&
                                    mcode_remote_fs_replace(app->remote, rem,
                                                            app->project_search_query,
                                                            app->project_search_replace,
                                                            &opts,
                                                            app->project_search_req,
                                                            sizeof app->project_search_req)) {
                                    app->project_search_loading = true;
                                } else {
                                    snprintf(app->project_search_err, sizeof app->project_search_err,
                                             "Remote machine is not connected.");
                                }
                            } else if (mcode_project_replace_text(root, is_git,
                                                           app->project_search_query,
                                                           app->project_search_replace,
                                                           &opts, &rres,
                                                           app->project_search_err,
                                                           sizeof app->project_search_err)) {
                                snprintf(app->project_search_status, sizeof app->project_search_status,
                                         "Replaced %d occurrence%s in %d file%s%s.",
                                         rres.replacements, rres.replacements == 1 ? "" : "s",
                                         rres.files_changed, rres.files_changed == 1 ? "" : "s",
                                         rres.files_skipped > 0 ? " (some large/binary files skipped)" : "");
                                mcode_ui_sync_open_file_tabs(app, root);
                                mcode_ui_refresh_workspace_git(app);
                                run_project_search_now(app, root, is_git, rem);
                                app_chrome_notify(app->chrome, ui, app->project_search_status,
                                                  rres.files_changed > 0 ? CUI_TONE_SUCCESS : CUI_TONE_INFO);
                            }
                        }
                        if (cui_is_focused(ui, cui_last_id(ui))) ctrl_focused = true;
                        if (cui_button(ui, "Cancel###ps-cancel-replace",
                                       .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM)) {
                            app->project_search_confirm_replace = false;
                        }
                        if (cui_is_focused(ui, cui_last_id(ui))) ctrl_focused = true;
                    }
                }
            }

            if (app->project_search_err[0]) {
                cui_alert(ui, app->project_search_err, .tone = CUI_TONE_DANGER);
            } else if (app->project_search_status[0]) {
                cui_alert(ui, app->project_search_status, .tone = CUI_TONE_SUCCESS);
            }

            /* Summary & Prev/Next result navigation */
            if (app->project_search_last_query[0] && !app->project_search_err[0]) {
                int file_count = 0;
                for (int i = 0; i < app->project_search_hit_count; ++i) {
                    bool dup = false;
                    for (int j = 0; j < i; ++j) {
                        if (strcmp(app->project_search_hits[j].rel_path,
                                   app->project_search_hits[i].rel_path) == 0) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup) file_count++;
                }
                char summary[160];
                if (app->project_search_hit_count > 0 &&
                    app->project_search_selected >= 0 &&
                    app->project_search_selected < app->project_search_hit_count) {
                    snprintf(summary, sizeof summary, "%d / %d  \xc2\xb7  %d file%s",
                             app->project_search_selected + 1, app->project_search_hit_count,
                             file_count, file_count == 1 ? "" : "s");
                } else {
                    snprintf(summary, sizeof summary, "%d match%s in %d file%s",
                             app->project_search_hit_count,
                             app->project_search_hit_count == 1 ? "" : "es",
                             file_count, file_count == 1 ? "" : "s");
                }
                cui_row(ui, .width = CUI_FILL, .pad_left = 2, .gap = 2, .align = CUI_ALIGN_CENTER) {
                    cui_text(ui, summary, .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED,
                             .width = CUI_FILL, .tabular = true, .nowrap = true);
                    if (app->project_search_hit_count > 0) {
                        cui_color hbg = right_hover_bg(ui, dark ? 0.12f : 0.08f);
                        bool phov = !hover_blocked &&
                                    rect_contains(cui_get_rect(ui, cui_make_id(ui, "ps-prev")), mp);
                        bool nhov = !hover_blocked &&
                                    rect_contains(cui_get_rect(ui, cui_make_id(ui, "ps-next")), mp);
                        if (draw_mini_icon_btn(ui, "ps-prev", CUI_ICON_CHEVRON_UP,
                                               22.0f, 12.0f, 5.0f, phov, hbg,
                                               CUI_COLOR_FOREGROUND, "Previous Result")) {
                            nav_step = -1;
                            nav_focus_id = cui_last_id(ui);
                        }
                        if (cui_is_focused(ui, cui_last_id(ui))) {
                            ctrl_focused = true;
                            nav_focus_id = cui_last_id(ui);
                        }
                        if (draw_mini_icon_btn(ui, "ps-next", CUI_ICON_CHEVRON_DOWN,
                                               22.0f, 12.0f, 5.0f, nhov, hbg,
                                               CUI_COLOR_FOREGROUND, "Next Result")) {
                            nav_step = 1;
                            nav_focus_id = cui_last_id(ui);
                        }
                        if (cui_is_focused(ui, cui_last_id(ui))) {
                            ctrl_focused = true;
                            nav_focus_id = cui_last_id(ui);
                        }
                    }
                }
            }
        }

        cui_separator(ui);

        /* Scrollable results grouped by file */
        cui_color sel_tint = app_theme_has_accent(ui)
            ? cui_color_of(ui, CUI_COLOR_ACCENT)
            : cui_color_of(ui, CUI_COLOR_INFO);
        char ps_scroll_id[48];
        mcode_ui_ws_scroll_id(app, "ps-hits", ps_scroll_id, sizeof ps_scroll_id);
        cui_rect view_r = cui_get_rect(ui, cui_make_id(ui, ps_scroll_id));
        cui_rect list_r = cui_get_rect(ui, cui_make_id(ui, "ps-hits-list"));
        bool scroll_ps_to_target = false;
        float scroll_ps_target = 0.0f;

        cui_scroll(ui, .id = ps_scroll_id, .width = CUI_FILL, .height = CUI_FILL,
                   .gap = 0, .fade_edges = true, .fade_color = bg) {
            cui_column(ui, .id = "ps-hits-list", .width = CUI_FILL,
                       .pad_left = 6, .pad_right = 10, .pad_top = 4, .pad_bottom = 12,
                       .gap = 1) {
                if (app->project_search_loading) {
                    cui_row(ui, .pad_x = 6, .pad_y = 8, .gap = 8, .align = CUI_ALIGN_CENTER) {
                        cui_spinner(ui, 13.0f);
                        cui_text(ui, "Searching remote project...", .size = 12.0f,
                                 .color = CUI_COLOR_TEXT_MUTED);
                    }
                } else if (app->project_search_hit_count == 0 && !app->project_search_err[0]) {
                    cui_box(ui, .width = CUI_FILL, .pad_x = 6, .pad_y = 8) {
                        cui_text(ui, app->project_search_last_query[0]
                                     ? "No matches found."
                                     : "Enter text or regex and press Enter to search across all files.",
                                 .size = 12.0f, .color = CUI_COLOR_TEXT_MUTED);
                    }
                }

                for (int i = 0; i < app->project_search_hit_count; ++i) {
                    const mcode_search_hit *h = &app->project_search_hits[i];
                    if (i == 0 || strcmp(h->rel_path, app->project_search_hits[i - 1].rel_path) != 0) {
                        int group_n = 1;
                        while (i + group_n < app->project_search_hit_count &&
                               strcmp(app->project_search_hits[i + group_n].rel_path, h->rel_path) == 0) {
                            group_n++;
                        }
                        char dir[512];
                        const char *base = h->rel_path;
                        mcode_ui_split_path_dir_base(h->rel_path, dir, sizeof dir, &base);
                        char cnt_buf[16];
                        snprintf(cnt_buf, sizeof cnt_buf, "%d", group_n);
                        cui_row(ui, .width = CUI_FILL, .pad_left = 4, .pad_right = 4,
                                .pad_top = (i == 0) ? 2 : 8, .pad_bottom = 2,
                                .gap = 5, .align = CUI_ALIGN_CENTER) {
                            mcode_ui_draw_file_type_icon(ui, base, false);
                            cui_text(ui, base, .font = CUI_FONT_MEDIUM, .size = 12.0f,
                                     .color = CUI_COLOR_FOREGROUND, .nowrap = true);
                            if (dir[0]) {
                                cui_text(ui, dir, .size = 11.0f, .color = CUI_COLOR_TEXT_MUTED,
                                         .width = CUI_FILL, .nowrap = true);
                            } else {
                                cui_spacer(ui);
                            }
                            cui_text(ui, cnt_buf, .size = 11.0f, .color = CUI_COLOR_TEXT_MUTED,
                                     .tabular = true, .nowrap = true);
                        }
                    }

                    cui_push_id_int(ui, i);
                    cui_id hid = cui_make_id(ui, "ps-hit");
                    cui_rect hit_r = cui_get_rect(ui, hid);
                    bool selected = (i == app->project_search_selected);
                    bool hov = !hover_blocked && rect_contains(hit_r, mp);
                    cui_color row_bg = selected
                        ? cui_mix(bg, sel_tint, hov ? (dark ? 0.27f : 0.19f)
                                                    : (dark ? 0.21f : 0.14f))
                        : (hov ? right_hover_bg(ui, dark ? 0.065f : 0.045f)
                               : CUI_RGBA(0x00000001u));
                    bool clk = cui_card_begin(ui, &(cui_card_opts){
                        .id = "ps-hit", .dir = CUI_ROW, .align = CUI_ALIGN_CENTER,
                        .width = CUI_FILL, .pad_x = 8, .pad_y = 3, .gap = 6,
                        .hoverable = true, .border = -1.0f, .radius = 5.0f,
                        .bg = row_bg,
                    });
                    char lbuf[16];
                    snprintf(lbuf, sizeof lbuf, "%d", h->line);
                    cui_text(ui, lbuf, .font = CUI_FONT_MONO, .size = 11.0f,
                             .color = selected ? CUI_COLOR_ACCENT : CUI_COLOR_TEXT_MUTED,
                             .tabular = true, .nowrap = true);
                    cui_text(ui, h->snippet, .font = CUI_FONT_MONO, .size = 11.5f,
                             .color = selected ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_SECONDARY,
                             .width = CUI_FILL, .nowrap = true);
                    cui_card_end(ui);
                    if (cui_is_focused(ui, hid)) {
                        ctrl_focused = true;
                        nav_focus_id = hid;
                    }
                    if (selected && app->project_search_scroll_pending &&
                        hit_r.h > 0.0f && view_r.h > 0.0f && list_r.h > 0.0f) {
                        if (hit_r.y < view_r.y || hit_r.y + hit_r.h > view_r.y + view_r.h) {
                            float target = (hit_r.y - list_r.y) - (view_r.h - hit_r.h) * 0.5f;
                            scroll_ps_target = target > 0.0f ? target : 0.0f;
                            scroll_ps_to_target = true;
                        }
                        app->project_search_scroll_pending = false;
                    }
                    if (clk) {
                        open_project_search_hit(app, ui, root, rem, i, hid);
                    }
                    cui_pop_id(ui);
                }
            }
        }
        if (scroll_ps_to_target) {
            cui_scroll_to(ui, ps_scroll_id, scroll_ps_target);
        }
    }

    if (nav_step == 0 && nav_focus_id != 0 && !mcode_ui_any_modal_open(app) && !app->file_ctx_open &&
        app->project_search_hit_count > 0) {
        if (cui_key_pressed(ui, CUI_KEY_DOWN)) {
            cui_key_consume(ui, CUI_KEY_DOWN);
            nav_step = 1;
        } else if (cui_key_pressed(ui, CUI_KEY_UP)) {
            cui_key_consume(ui, CUI_KEY_UP);
            nav_step = -1;
        }
    }
    if (nav_step != 0 && app->project_search_hit_count > 0) {
        int cur = app->project_search_selected;
        int next = (nav_step > 0)
            ? ((cur < 0 || cur + 1 >= app->project_search_hit_count) ? 0 : cur + 1)
            : ((cur <= 0 || cur >= app->project_search_hit_count)
                   ? (app->project_search_hit_count - 1) : cur - 1);
        open_project_search_hit(app, ui, root, rem, next, nav_focus_id);
    }

    if (esc_pressed && (input_was_focused || ctrl_focused)) {
        cui_key_consume(ui, CUI_KEY_ESCAPE);
        if (app->project_search_confirm_replace) {
            app->project_search_confirm_replace = false;
        } else {
            app->project_search_open = false;
            app->project_search_active = false;
            app->project_search_restore_focus = 0;
        }
    }
}

void mcode_ui_draw_diff(mcode_app *app, cui_ctx *ui, mcode_thread *thread) {
    mcode_project *proj = NULL;
    mcode_thread *act_thread = NULL;
    char workdir[MCODE_PATH_MAX] = "";
    bool ws_is_git = false;
    mcode_remote_ws_ref rem;
    memset(&rem, 0, sizeof rem);
    (void)mcode_ui_active_workspace(app, workdir, sizeof workdir, &ws_is_git, &rem, &proj, &act_thread);
    if (thread) act_thread = thread;
    char proj_id[MCODE_ID_MAX] = "";
    if (proj) snprintf(proj_id, sizeof proj_id, "%s", proj->id);
    char proj_name[MCODE_NAME_MAX];
    snprintf(proj_name, sizeof proj_name, "%s", proj ? proj->name : "Project");

    bool is_remote = mcode_remote_ws_is_set(&rem);
    const mcode_remote_worker *rem_worker = (is_remote && app->remote)
        ? mcode_remote_find_worker(app->remote, rem.worker_id) : NULL;
    mcode_worker_link_state rem_link = is_remote
        ? mcode_remote_worker_link(app->remote, rem_worker) : MCODE_WORKER_LINK_ONLINE;
    bool rem_offline = is_remote && (!rem_worker || !rem_worker->online);
    bool rem_connecting = is_remote && rem_worker && rem_worker->online && !rem_worker->state_synced;
    bool rem_legacy = is_remote && rem_worker && rem_worker->online && rem_worker->state_synced &&
                      !rem_worker->supports_workspace_rpc;
    bool has_cached_remote = is_remote && !rem_legacy &&
                             mcode_remote_ws_eq(&app->git_remote, &rem) &&
                             strcmp(app->git_workdir, workdir) == 0 &&
                             (app->git_file_count > 0 || app->file_tree.count > 0);

    cui_color bg = right_sidebar_bg(ui);
    bool show_tabs = app->project_search_open || app->emulator_open || app->ios_open;

    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .bg = bg, .gap = 0) {
        if (show_tabs) {
            draw_right_sidebar_tabs(app, ui);
            cui_separator(ui);
        }

        if (app->ios_open && app->ios_active) {
            mcode_ui_draw_ios(app, ui);
        } else if (app->emulator_open && app->emulator_active) {
            mcode_ui_draw_android(app, ui);
        } else if (rem_legacy || ((rem_offline || rem_connecting) && !has_cached_remote)) {
            const char *wname = (act_thread && act_thread->remote_worker_name[0]) ? act_thread->remote_worker_name
                              : (proj && proj->remote_worker_name[0]) ? proj->remote_worker_name
                              : (rem_worker && rem_worker->name[0]) ? rem_worker->name
                                                                    : "remote machine";
            bool show_spinner = rem_connecting ||
                                (rem_offline && rem_link != MCODE_WORKER_LINK_OFFLINE);
            const char *msg = rem_legacy
                ? "Update Mcode on this remote machine to enable Remote Git & file explorer."
                : rem_connecting
                    ? "Connecting to remote host..."
                    : (rem_link != MCODE_WORKER_LINK_OFFLINE)
                        ? "Reconnecting to remote host..."
                        : "Remote machine is offline. Reconnect the worker to browse Git & files.";
            cui_column(ui, .id = "remote-ws-placeholder", .width = CUI_FILL, .height = CUI_FILL,
                       .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                       .pad = 24, .gap = 8) {
                if (show_spinner) {
                    cui_spinner(ui, 20.0f);
                } else {
                    cui_icon(ui, CUI_ICON_MONITOR, 22, CUI_COLOR_TEXT_MUTED);
                }
                cui_text(ui, wname, .font = CUI_FONT_MEDIUM, .size = 13.5f,
                         .color = CUI_COLOR_TEXT_SECONDARY);
                cui_text(ui, msg,
                         .size = 12.0f, .color = CUI_COLOR_TEXT_MUTED,
                         .align = CUI_TEXT_CENTER);
            }
        } else if (!workdir[0]) {
            cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
                       .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                       .pad = 20, .gap = 8) {
                cui_icon(ui, CUI_ICON_FOLDER_OPEN, 20, CUI_COLOR_TEXT_MUTED);
                cui_text(ui, "No project open", .font = CUI_FONT_MEDIUM, .size = 13.5f,
                         .color = CUI_COLOR_TEXT_SECONDARY);
            }
        } else {
            /* Keep both Git changes and file tree synced with the active project */
            bool ws_mismatch = !rem_offline && !rem_connecting && (
                               (strcmp(app->git_workdir, workdir) != 0) ||
                               (is_remote != mcode_remote_ws_is_set(&app->git_remote)) ||
                               (is_remote && !mcode_remote_ws_eq(&app->git_remote, &rem)) ||
                               (!is_remote && (app->file_tree.is_remote ||
                                               strcmp(app->file_tree.root_path, workdir) != 0)) ||
                               (is_remote && !app->git_remote_loaded && !app->git_remote_loading));
            if (ws_mismatch) {
                mcode_ui_refresh_workspace_git(app);
            }

            if (has_cached_remote &&
                (rem_link == MCODE_WORKER_LINK_RECONNECTING || rem_link == MCODE_WORKER_LINK_OFFLINE)) {
                bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
                cui_color bbg = cui_mix(bg, cui_color_of(ui, CUI_COLOR_WARNING),
                                        dark ? 0.14f : 0.10f);
                cui_row(ui, .id = "remote-ws-offline-banner", .width = CUI_FILL,
                        .pad_x = 10, .pad_y = 5, .gap = 6,
                        .bg = bbg, .align = CUI_ALIGN_CENTER) {
                    if (rem_link == MCODE_WORKER_LINK_RECONNECTING) {
                        cui_spinner(ui, 11.0f);
                    } else {
                        cui_icon(ui, CUI_ICON_TRIANGLE_ALERT, 12.0f, CUI_COLOR_WARNING);
                    }
                    cui_text(ui,
                             rem_link == MCODE_WORKER_LINK_RECONNECTING
                                 ? "Reconnecting — showing last synced files"
                                 : "Offline — showing last synced files",
                             .size = 11.5f, .color = CUI_COLOR_TEXT_SECONDARY,
                             .width = CUI_FILL, .nowrap = true);
                }
                cui_separator(ui);
            }

            if (app->project_search_open && app->project_search_active) {
                draw_right_sidebar_search(app, ui, workdir, ws_is_git, &rem);
            } else {
                update_file_drag(app, ui, workdir);
                draw_right_sidebar_top_header(app, ui);

                int staged_count = 0, unstaged_count = 0;
                count_git_groups(app, &staged_count, &unstaged_count);
                bool any_changes_expanded = app->store.changes_expanded ||
                                            (staged_count > 0 && app->staged_expanded);
                bool files_open = app->store.files_expanded;
                bool has_git = !proj || proj->is_git_repo || (thread && thread->is_worktree);

                if (any_changes_expanded && files_open) {
                    /* Both sections open: draggable vertical split just like VS Code */
                    cui_split(ui, "mcode-right-vsplit", &app->store.right_split_ratio,
                              .vertical = true, .min_first = 140, .min_second = 120,
                              .width = CUI_FILL, .height = CUI_FILL) {
                        /* Upper pane: Commit + Staged/Unstaged Changes */
                        cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .bg = bg, .gap = 0) {
                            if (has_git) {
                                draw_source_control_commit_box(app, ui, thread, proj, workdir);
                            }
                            if (staged_count == 0) {
                                draw_change_group_header(app, ui, workdir, "sc-grp-changes",
                                                         "Changes", unstaged_count,
                                                         &app->store.changes_expanded, false, true);
                            }
                            proj = proj_id[0] ? mcode_store_find_project(&app->store, proj_id) : NULL;
                            draw_source_control_lists(app, ui, proj, workdir, has_git);
                        }
                        cui_split_next(ui);
                        /* Lower pane: Project Files Tree */
                        cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .bg = bg, .gap = 0) {
                            cui_separator(ui);
                            draw_files_header(app, ui, proj_name, workdir);
                            draw_files_tree_body(app, ui, workdir);
                        }
                    }
                } else if (any_changes_expanded && !files_open) {
                    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .bg = bg, .gap = 0) {
                        if (has_git) {
                            draw_source_control_commit_box(app, ui, thread, proj, workdir);
                        }
                        if (staged_count == 0) {
                            draw_change_group_header(app, ui, workdir, "sc-grp-changes",
                                                     "Changes", unstaged_count,
                                                     &app->store.changes_expanded, false, true);
                        }
                        proj = proj_id[0] ? mcode_store_find_project(&app->store, proj_id) : NULL;
                        draw_source_control_lists(app, ui, proj, workdir, has_git);
                    }
                    cui_separator(ui);
                    draw_files_header(app, ui, proj_name, workdir);
                } else if (!any_changes_expanded && files_open) {
                    if (has_git) {
                        draw_source_control_commit_box(app, ui, thread, proj, workdir);
                    }
                    if (staged_count > 0) {
                        draw_change_group_header(app, ui, workdir, "sc-grp-staged",
                                                 "Staged Changes", staged_count,
                                                 &app->staged_expanded, true, false);
                    }
                    draw_change_group_header(app, ui, workdir, "sc-grp-changes",
                                             "Changes", unstaged_count,
                                             &app->store.changes_expanded, false, true);
                    cui_separator(ui);
                    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .bg = bg, .gap = 0) {
                        draw_files_header(app, ui, proj_name, workdir);
                        draw_files_tree_body(app, ui, workdir);
                    }
                } else {
                    if (has_git) {
                        draw_source_control_commit_box(app, ui, thread, proj, workdir);
                    }
                    if (staged_count > 0) {
                        draw_change_group_header(app, ui, workdir, "sc-grp-staged",
                                                 "Staged Changes", staged_count,
                                                 &app->staged_expanded, true, false);
                    }
                    draw_change_group_header(app, ui, workdir, "sc-grp-changes",
                                             "Changes", unstaged_count,
                                             &app->store.changes_expanded, false, true);
                    cui_separator(ui);
                    draw_files_header(app, ui, proj_name, workdir);
                }
            }
        }
    }
}

static mcode_inspector_tab *find_inspector_tab_by_id(mcode_app *app, int tab_id) {
    if (!app || tab_id <= 0) return NULL;
    for (int i = 0; i < app->tab_count; ++i) {
        if (app->tabs[i].id == tab_id) return &app->tabs[i];
    }
    return NULL;
}

static bool path_needs_mention_quotes(const char *path) {
    if (!path) return false;
    for (const char *p = path; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (isspace(c) || c == '"' || c == '\'' || c == ',' || c == ';' ||
            c == '(' || c == ')' || c == '[' || c == ']') {
            return true;
        }
    }
    return false;
}

static void format_file_range_header(const mcode_thread *thread, const char *workdir,
                                     const char *rel_path, int start_line, int end_line,
                                     char *out, size_t cap) {
    char display[MCODE_PATH_MAX + 512];
    const char *src = rel_path ? rel_path : "";
    if (workdir && workdir[0] && thread && thread->workdir[0] &&
        strcmp(workdir, thread->workdir) != 0) {
        snprintf(display, sizeof display, "%s/%s", workdir, src);
        src = display;
    }
    bool quoted = path_needs_mention_quotes(src);
    if (start_line > 0 && end_line > start_line) {
        snprintf(out, cap, quoted ? "@\"%s\":L%d-L%d" : "@%s:L%d-L%d",
                 src, start_line, end_line);
    } else if (start_line > 0) {
        snprintf(out, cap, quoted ? "@\"%s\":L%d" : "@%s:L%d", src, start_line);
    } else {
        snprintf(out, cap, quoted ? "@\"%s\"" : "@%s", src);
    }
}

static bool send_inspector_tab_to_chat(mcode_app *app, cui_ctx *ui,
                                       const mcode_inspector_tab *tab) {
    if (!app || !tab) return false;
    mcode_tab_kind kind = tab->kind;
    char workdir[MCODE_PATH_MAX];
    char rel_path[512];
    char commit_hash[48];
    char diff_status[4];
    snprintf(workdir, sizeof workdir, "%s", tab->workdir);
    snprintf(rel_path, sizeof rel_path, "%s", tab->rel_path);
    snprintf(commit_hash, sizeof commit_hash, "%s", tab->commit_hash);
    snprintf(diff_status, sizeof diff_status, "%s", tab->diff_status);

    if (kind == MCODE_TAB_FILE) {
        int s0 = 0, s1 = 0, l0 = 0, l1 = 0;
        if (!tab->is_binary && tab->text &&
            mcode_ui_extract_selection_lines(tab->text, tab->editor_cursor, tab->editor_anchor,
                                             &s0, &s1, &l0, &l1)) {
            size_t slen = (size_t)(s1 - s0);
            char *sel_copy = malloc(slen + 1);
            if (!sel_copy) return false;
            memcpy(sel_copy, tab->text + s0, slen);
            sel_copy[slen] = '\0';
            const mcode_thread *t = mcode_store_selected_thread(&app->store);
            char hdr[MCODE_PATH_MAX + 560];
            format_file_range_header(t, workdir, rel_path, l0, l1, hdr, sizeof hdr);
            bool ok = mcode_ui_send_snippet_to_chat(app, ui, hdr, mcode_lang_from_path(rel_path),
                                                    sel_copy, slen,
                                                    "Sent selection to chat.");
            free(sel_copy);
            return ok;
        }
        char target[MCODE_PATH_MAX + 512];
        if (workdir[0]) snprintf(target, sizeof target, "%s/%s", workdir, rel_path);
        else snprintf(target, sizeof target, "%s", rel_path);
        return mcode_ui_send_path_to_chat(app, ui, target, 0, false);
    }

    if (kind == MCODE_TAB_DIFF) {
        char target[MCODE_PATH_MAX + 512];
        if (workdir[0] && strcmp(diff_status, "D") != 0) {
            snprintf(target, sizeof target, "%s/%s", workdir, rel_path);
        } else {
            snprintf(target, sizeof target, "%s", rel_path);
        }
        return mcode_ui_send_path_to_chat(app, ui, target, 0, false);
    }

    if (kind == MCODE_TAB_COMMIT) {
        int s0 = 0, s1 = 0, l0 = 0, l1 = 0;
        char hdr[96];
        if (tab->text &&
            mcode_ui_extract_selection_lines(tab->text, tab->editor_cursor, tab->editor_anchor,
                                             &s0, &s1, &l0, &l1)) {
            size_t slen = (size_t)(s1 - s0);
            char *sel_copy = malloc(slen + 1);
            if (!sel_copy) return false;
            memcpy(sel_copy, tab->text + s0, slen);
            sel_copy[slen] = '\0';
            snprintf(hdr, sizeof hdr, "Commit %.8s:", commit_hash[0] ? commit_hash : "diff");
            bool ok = mcode_ui_send_snippet_to_chat(app, ui, hdr, "diff",
                                                    sel_copy, slen,
                                                    "Sent commit excerpt to chat.");
            free(sel_copy);
            return ok;
        }
        snprintf(hdr, sizeof hdr, "commit %.8s", commit_hash[0] ? commit_hash : "HEAD");
        return mcode_ui_send_snippet_to_chat(app, ui, hdr, NULL, NULL, 0,
                                             "Mentioned commit in chat.");
    }
    return false;
}

static void copy_editor_selection_to_clipboard(cui_ctx *ui, const mcode_inspector_tab *tab) {
    if (!ui || !tab || !tab->text) return;
    int s0 = 0, s1 = 0;
    if (!mcode_ui_extract_selection_lines(tab->text, tab->editor_cursor, tab->editor_anchor,
                                          &s0, &s1, NULL, NULL)) {
        return;
    }
    size_t n = (size_t)(s1 - s0);
    char *tmp = malloc(n + 1);
    if (!tmp) return;
    memcpy(tmp, tab->text + s0, n);
    tmp[n] = '\0';
    cui_clipboard_set(ui, tmp);
    free(tmp);
}

void mcode_ui_open_terminal_context_menu(mcode_app *app, cui_ctx *ui,
                                         const char *cwd, const char *project_id) {
    if (!app || !ui) return;
    open_file_context_menu(app, ui, MCODE_FILE_CTX_TERM, 0,
                           false, false, false, false, false, false,
                           cwd, "");
    snprintf(app->file_ctx_label, sizeof app->file_ctx_label, "%s",
             project_id ? project_id : "");
}

void mcode_ui_open_logcat_context_menu(mcode_app *app, cui_ctx *ui) {
    if (!app || !ui) return;
    open_file_context_menu(app, ui, MCODE_FILE_CTX_LOGCAT, 0,
                           false, false, false, false, false, false,
                           "", "");
}

static void join_ctx_path(char *out, size_t cap, const char *workdir, const char *rel_path) {
    if (!out || cap == 0) return;
    if (!workdir || !workdir[0]) {
        snprintf(out, cap, "%s", rel_path ? rel_path : "");
        return;
    }
    if (!rel_path || !rel_path[0]) {
        snprintf(out, cap, "%s", workdir);
        return;
    }
    size_t wlen = strlen(workdir);
    bool win_style = (strchr(workdir, '\\') != NULL && strchr(workdir, '/') == NULL);
    bool has_sep = (workdir[wlen - 1] == '/' || workdir[wlen - 1] == '\\');
    int n = snprintf(out, cap, has_sep ? "%s%s" : (win_style ? "%s\\%s" : "%s/%s"), workdir, rel_path);
    if (win_style && n > 0) {
        size_t start = has_sep ? wlen : (wlen + 1);
        for (size_t i = start; out[i]; ++i) {
            if (out[i] == '/') out[i] = '\\';
        }
    }
}

static void append_selected_tree_paths_rec(const mcode_file_tree *tree, int first_idx, int depth,
                                           const char *workdir, bool relative, mcode_str *out) {
    if (!tree || !out || depth > 48) return;
    for (int idx = first_idx; idx >= 0 && idx < tree->count; idx = tree->nodes[idx].next_sibling) {
        const mcode_fs_node *n = &tree->nodes[idx];
        if (n->selected && n->rel_path[0]) {
            if (out->len > 0) mcode_str_append(out, "\n", 1);
            if (relative) {
                mcode_str_append_cstr(out, n->rel_path);
            } else {
                char full[MCODE_PATH_MAX + 512];
                join_ctx_path(full, sizeof full, workdir, n->rel_path);
                mcode_str_append_cstr(out, full);
            }
        }
        if (n->is_dir && n->expanded && n->first_child >= 0) {
            append_selected_tree_paths_rec(tree, n->first_child, depth + 1, workdir, relative, out);
        }
    }
}

static void copy_selected_tree_paths(mcode_app *app, cui_ctx *ui,
                                     const char *workdir, bool relative) {
    mcode_str sb;
    mcode_str_init(&sb);
    append_selected_tree_paths_rec(&app->file_tree, app->file_tree.first_root, 0,
                                   workdir, relative, &sb);
    if (sb.len > 0) {
        cui_clipboard_set(ui, mcode_str_cstr(&sb));
    }
    mcode_str_free(&sb);
}

void mcode_ui_draw_file_context_menu(mcode_app *app, cui_ctx *ui) {
    if (!app || !ui) return;
    if (!app->file_ctx_open) {
        if (app->file_ctx_swallow_left && !cui_mouse_down(ui, CUI_MOUSE_LEFT)) {
            app->file_ctx_swallow_left = false;
        }
        return;
    }
    if (mcode_ui_any_modal_open(app)) {
        app->file_ctx_open = false;
        return;
    }

    bool just_opened = app->file_ctx_opened_this_frame;
    app->file_ctx_opened_this_frame = false;

    cui_id menu_id = cui_make_id(ui, "mcode-file-ctx-menu");
    cui_rect menu_rect = cui_get_rect(ui, menu_id);
    cui_vec2 mp = cui_mouse_pos(ui);

    if (!just_opened) {
        if (cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
            app->file_ctx_open = false;
            cui_key_consume(ui, CUI_KEY_ESCAPE);
            return;
        }
        bool lclick_out = cui_mouse_clicked(ui, CUI_MOUSE_LEFT) && !rect_contains(menu_rect, mp);
        bool rclick_out = cui_mouse_clicked(ui, CUI_MOUSE_RIGHT) && !rect_contains(menu_rect, mp);
        bool mclick_out = cui_mouse_clicked(ui, CUI_MOUSE_MIDDLE) && !rect_contains(menu_rect, mp);
        if (lclick_out || rclick_out || mclick_out) {
            app->file_ctx_open = false;
            if (lclick_out && cui_mouse_down(ui, CUI_MOUSE_LEFT)) {
                app->file_ctx_swallow_left = true;
            }
            return;
        }
    }

    const char *workdir = app->file_ctx_workdir;
    const char *rel_path = app->file_ctx_rel_path;
    const char *full_path = app->file_ctx_full_path;
    bool ctx_remote = mcode_remote_ws_is_set(&app->file_ctx_remote);
    bool has_workdir = (workdir[0] != '\0');
    bool has_rel = (has_workdir && rel_path[0] != '\0');
    int tree_diff_idx = -1;
    if (app->file_ctx_kind == MCODE_FILE_CTX_TREE && !app->file_ctx_is_dir) {
        tree_diff_idx = find_diff_index_for_path(app, rel_path);
    } else if (app->file_ctx_kind == MCODE_FILE_CTX_CHAT && !app->file_ctx_is_dir &&
               has_rel && app->git_workdir[0] && strcmp(workdir, app->git_workdir) == 0) {
        tree_diff_idx = find_diff_index_for_path(app, rel_path);
    }

    char ed_lbl[64];
    mcode_ui_editor_action_label(app, ed_lbl, sizeof ed_lbl);

    mcode_inspector_tab *editor_ctx_tab = NULL;
    bool editor_ctx_has_sel = false;
    cui_vterm_session *term_ctx = NULL;
    int tab_ctx_idx = -1;
    bool tab_ctx_has_path = false;
    bool tab_ctx_can_reveal = false;
    bool lc_has_sel = false;
    bool lc_has_crash = false;
    int lc_vis_count = 0;
    int lc_total_count = 0;
    if (app->file_ctx_kind == MCODE_FILE_CTX_EDITOR) {
        editor_ctx_tab = find_inspector_tab_by_id(app, app->file_ctx_index);
        if (!editor_ctx_tab) {
            app->file_ctx_open = false;
            return;
        }
        editor_ctx_has_sel = (!editor_ctx_tab->is_binary && editor_ctx_tab->text &&
                              editor_ctx_tab->editor_cursor != editor_ctx_tab->editor_anchor);
    } else if (app->file_ctx_kind == MCODE_FILE_CTX_TERM) {
        term_ctx = app->store.show_terminal_panel ? mcode_ui_active_terminal(app) : NULL;
        if (!term_ctx) {
            app->file_ctx_open = false;
            return;
        }
    } else if (app->file_ctx_kind == MCODE_FILE_CTX_TAB) {
        for (int i = 0; i < app->tab_count; ++i) {
            if (app->tabs[i].id == app->file_ctx_index) {
                tab_ctx_idx = i;
                break;
            }
        }
        if (tab_ctx_idx < 0) {
            app->file_ctx_open = false;
            return;
        }
        const mcode_inspector_tab *t = &app->tabs[tab_ctx_idx];
        bool is_file_or_diff = (t->kind == MCODE_TAB_FILE || t->kind == MCODE_TAB_DIFF);
        bool deleted = (t->kind == MCODE_TAB_FILE) ? t->disk_deleted
                     : (t->kind == MCODE_TAB_DIFF ? (strcmp(t->diff_status, "D") == 0) : true);
        tab_ctx_has_path = is_file_or_diff && has_rel;
        tab_ctx_can_reveal = tab_ctx_has_path && !deleted && !ctx_remote;
    } else if (app->file_ctx_kind == MCODE_FILE_CTX_LOGCAT) {
        if (!mcode_ui_android_logcat_ctx_info(app, &lc_has_sel, &lc_has_crash,
                                              &lc_vis_count, &lc_total_count)) {
            app->file_ctx_open = false;
            return;
        }
    }

    bool tree_matches_wd = has_workdir && app->file_tree.root_path[0] &&
                           strcmp(app->file_tree.root_path, workdir) == 0;
    int tree_sel_count = (app->file_ctx_kind == MCODE_FILE_CTX_TREE && tree_matches_wd)
                       ? mcode_file_tree_selected_count(&app->file_tree) : 0;
    bool tree_multi = (tree_sel_count > 1);
    int tree_sel_files = 0;
    if (tree_multi) {
        for (int i = 0; i < app->file_tree.count; ++i) {
            if (app->file_tree.nodes[i].selected && !app->file_tree.nodes[i].is_dir &&
                !mcode_media_has_external_ext(app->file_tree.nodes[i].rel_path)) {
                ++tree_sel_files;
            }
        }
    }

    bool tree_ext = !app->file_ctx_is_dir && app->file_ctx_is_external;
    bool chg_can_open = !app->file_ctx_is_deleted && has_workdir && !app->file_ctx_is_external;
    bool chg_can_gitignore = has_rel && strcmp(rel_path, ".gitignore") != 0;
    bool chat_ext = !app->file_ctx_is_dir && !app->file_ctx_is_image && app->file_ctx_is_external;

    int item_count = 0;
    int sep_count = 0;
    if (app->file_ctx_kind == MCODE_FILE_CTX_TREE) {
        if (tree_multi) {
            item_count = (tree_sel_files > 0 ? 1 : 0) + 1 + 2 + 1;
            sep_count = 2;
        } else {
            int top_primary = app->file_ctx_is_dir
                ? (has_workdir ? 3 : 1)
                : ((tree_ext ? (has_workdir && !ctx_remote ? 1 : 0) : 1) +
                   (tree_diff_idx >= 0 ? 1 : 0));
            item_count = top_primary + 1;
            if (has_workdir) {
                item_count += 2 + (ctx_remote ? 0 : (tree_ext ? 1 : 3)) + (has_rel ? 2 : 0);
                sep_count = 1 + (ctx_remote ? 0 : 1) + (has_rel ? 1 : 0);
            }
        }
    } else if (app->file_ctx_kind == MCODE_FILE_CTX_CHANGE) {
        item_count = 1 + (chg_can_open ? 1 : 0) + 1;
        if (has_workdir) {
            sep_count = 1 + (has_rel ? 1 : 0);
            item_count += 1 + (!app->file_ctx_is_staged ? 1 : 0) +
                          (chg_can_gitignore ? 1 : 0) +
                          (app->file_ctx_is_conflicted ? 2 : 0) +
                          (!app->file_ctx_is_deleted && !ctx_remote ? 3 : 0) +
                          (has_rel ? 2 : 0);
        }
    } else if (app->file_ctx_kind == MCODE_FILE_CTX_FILES_HDR) {
        item_count = 2 + (has_workdir ? (ctx_remote ? 3 : 5) : 0);
        sep_count = has_workdir ? 1 : 0;
    } else if (app->file_ctx_kind == MCODE_FILE_CTX_CHAT) {
        if (app->file_ctx_is_image && app->file_ctx_remote.worker_id[0]) {
            item_count = 2 + (full_path[0] ? 1 : 0);
            sep_count = 1;
        } else {
            if (!app->file_ctx_is_dir) item_count += 1 + (tree_diff_idx >= 0 ? 1 : 0);
            item_count += 3 + (chat_ext ? 0 : 2) + (has_rel ? 1 : 0);
            sep_count += 2;
        }
    } else if (app->file_ctx_kind == MCODE_FILE_CTX_EDITOR) {
        item_count = 1 + (editor_ctx_has_sel ? 1 : 0);
        if (editor_ctx_tab->kind == MCODE_TAB_FILE && has_workdir) {
            int extra = (ctx_remote ? 0 : 1) + (has_rel ? 2 : 0);
            if (extra > 0) {
                sep_count = 1;
                item_count += extra;
            }
        } else if (editor_ctx_tab->kind == MCODE_TAB_COMMIT && editor_ctx_tab->commit_hash[0]) {
            sep_count = 1;
            item_count += 1;
        }
    } else if (app->file_ctx_kind == MCODE_FILE_CTX_TERM) {
        item_count = 7;
        sep_count = 1;
    } else if (app->file_ctx_kind == MCODE_FILE_CTX_TAB) {
        item_count = 3 + (tab_ctx_can_reveal ? 1 : 0) + (tab_ctx_has_path ? 2 : 0);
        sep_count = (tab_ctx_can_reveal || tab_ctx_has_path) ? 1 : 0;
    } else if (app->file_ctx_kind == MCODE_FILE_CTX_LOGCAT) {
        item_count = 3 + (lc_has_crash ? 1 : 0) + (lc_has_sel ? 1 : 0) + 1;
        sep_count = 1;
    }

    float w = context_menu_width();
    float row_h = context_menu_row_height(ui);
    int total_rows = item_count + sep_count;
    float exact_h = (float)item_count * row_h + (float)sep_count * 5.0f +
                    (float)(total_rows > 1 ? total_rows - 1 : 0) * 1.0f + 8.0f;
    float est_h = (!just_opened && menu_rect.h > 0.0f) ? menu_rect.h : exact_h;

    cui_rect root_r = cui_get_rect(ui, cui_make_id(ui, "mcode-root-stack"));
    cui_vec2 vp = cui_app_size(NULL);
    float origin_x = root_r.w > 0.0f ? root_r.x : 0.0f;
    float origin_y = root_r.h > 0.0f ? root_r.y : 0.0f;
    float avail_w = root_r.w > 0.0f ? root_r.w : vp.x;
    float avail_h = root_r.h > 0.0f ? root_r.h : vp.y;

    float x = app->file_ctx_x - origin_x;
    float y = app->file_ctx_y - origin_y + 2.0f;
    if (avail_w > 0.0f && x + w > avail_w - 8.0f) x = avail_w - 8.0f - w;
    if (x < 8.0f) x = 8.0f;
    /* Keep right-edge menus clear of active bottom-right toasts (which render above popups). */
    float bottom_limit = avail_h - 8.0f;
    bool in_toast_x = app->file_ctx_avoid_toast && avail_w > 0.0f &&
                      (x + w > avail_w - 384.0f);
    if (in_toast_x && avail_h > 140.0f && avail_h - 120.0f < bottom_limit) {
        bottom_limit = avail_h - 120.0f;
    }
    if (avail_h > 0.0f && y + est_h > bottom_limit) {
        y = (app->file_ctx_y - origin_y) - est_h - 2.0f;
    }
    if (y < 8.0f) y = 8.0f;
    if (in_toast_x && avail_h > 0.0f && y + est_h > bottom_limit &&
        avail_w - 384.0f - w >= 8.0f) {
        x = avail_w - 384.0f - w;
    }

    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color bdr = dark ? cui_color_of(ui, CUI_COLOR_BORDER)
                         : cui_alpha(CUI_RGBA(0x000000ffu), 0.10f);
    bool close_now = false;

    cui_box(ui, .pad_left = x, .pad_top = y) {
        cui_box(ui, .id = "mcode-file-ctx-menu", .dir = CUI_STACK,
                .width = CUI_PX(w),
                .bg = CUI_COLOR_SURFACE_RAISED,
                .border = 1.0f,
                .border_color = bdr,
                .radius = 10.0f,
                .elevation = CUI_ELEVATION_FLOATING) {
            (void)cui_canvas(ui, "file-ctx-bg", CUI_FILL, CUI_FILL, NULL, NULL, 0);

            cui_column(ui, .width = CUI_FILL, .pad = 4, .gap = 1) {
                if (app->file_ctx_kind == MCODE_FILE_CTX_TREE) {
                    if (tree_multi) {
                        if (tree_sel_files > 0) {
                            char open_lbl[48];
                            snprintf(open_lbl, sizeof open_lbl, "Open %d %s",
                                     tree_sel_files, tree_sel_files == 1 ? "File" : "Files");
                            if (draw_context_menu_item(ui, "fs-open-multi", CUI_ICON_FILE_TEXT,
                                                       open_lbl, false)) {
                                int opened = 0;
                                for (int i = 0; i < app->file_tree.count &&
                                                opened < MCODE_MAX_INSPECTOR_TABS; ++i) {
                                    const mcode_fs_node *n = &app->file_tree.nodes[i];
                                    if (!n->selected || n->is_dir) continue;
                                    if (mcode_ui_open_file_preview(app, ui, workdir, n->rel_path) ==
                                        MCODE_OPEN_FILE_OPENED) {
                                        ++opened;
                                    }
                                }
                                close_now = true;
                            }
                        }
                        {
                            char chat_lbl[48];
                            snprintf(chat_lbl, sizeof chat_lbl, "Mention %d in Chat",
                                     tree_sel_count);
                            if (draw_context_menu_item(ui, "fs-send-chat", CUI_ICON_MESSAGE_SQUARE,
                                                       chat_lbl, false)) {
                                int sent = 0;
                                for (int i = 0; i < app->file_tree.count; ++i) {
                                    const mcode_fs_node *n = &app->file_tree.nodes[i];
                                    if (!n->selected) continue;
                                    char full[MCODE_PATH_MAX + 512];
                                    snprintf(full, sizeof full, "%s/%s", workdir, n->rel_path);
                                    if (mcode_ui_send_path_to_chat(app, ui, full, 0, n->is_dir)) {
                                        ++sent;
                                    }
                                }
                                if (sent > 1 && app->chrome) {
                                    char msg[64];
                                    snprintf(msg, sizeof msg, "Mentioned %d items in chat.", sent);
                                    app_chrome_notify(app->chrome, ui, msg, CUI_TONE_INFO);
                                }
                                close_now = true;
                            }
                        }
                        draw_context_menu_sep(ui);
                        if (draw_context_menu_item(ui, "fs-copy-path", CUI_ICON_COPY,
                                                   "Copy Paths", false)) {
                            copy_selected_tree_paths(app, ui, workdir, false);
                            close_now = true;
                        }
                        if (draw_context_menu_item(ui, "fs-copy-rel", CUI_ICON_COPY,
                                                   "Copy Relative Paths", false)) {
                            copy_selected_tree_paths(app, ui, workdir, true);
                            close_now = true;
                        }
                        draw_context_menu_sep(ui);
                        {
                            char del_lbl[48];
                            snprintf(del_lbl, sizeof del_lbl, "Delete %d Items", tree_sel_count);
                            if (draw_context_menu_item_ex(ui, "fs-delete", CUI_ICON_TRASH_2,
                                                          del_lbl, false, true)) {
                                delete_selected_file_tree_items(app, ui, workdir, rel_path);
                                close_now = true;
                            }
                        }
                    } else {
                        if (app->file_ctx_is_dir) {
                            if (draw_context_menu_item(ui, "fs-toggle",
                                                       app->file_ctx_is_expanded ? CUI_ICON_CHEVRON_RIGHT
                                                                                 : CUI_ICON_CHEVRON_DOWN,
                                                       app->file_ctx_is_expanded ? "Collapse Folder"
                                                                                 : "Expand Folder",
                                                       false)) {
                                int idx = app->file_ctx_index;
                                if (idx >= 0 && idx < app->file_tree.count &&
                                    strcmp(app->file_tree.nodes[idx].rel_path, rel_path) == 0) {
                                    mcode_ui_toggle_file_tree_node(app, idx);
                                }
                                close_now = true;
                            }
                            if (has_workdir) {
                                if (draw_context_menu_item(ui, "fs-new-file", CUI_ICON_PLUS,
                                                           "New File Here...", false)) {
                                    mcode_ui_open_fs_modal(app, MCODE_FS_MODAL_NEW_FILE, workdir, rel_path);
                                    close_now = true;
                                }
                                if (draw_context_menu_item(ui, "fs-new-dir", CUI_ICON_FOLDER,
                                                           "New Folder Here...", false)) {
                                    mcode_ui_open_fs_modal(app, MCODE_FS_MODAL_NEW_FOLDER, workdir, rel_path);
                                    close_now = true;
                                }
                            }
                        } else {
                            if (tree_ext) {
                                if (has_workdir && !ctx_remote &&
                                    draw_context_menu_item(ui, "fs-ext", CUI_ICON_EXTERNAL_LINK,
                                                           "Open Externally", false)) {
                                    char full[MCODE_PATH_MAX + 512];
                                    snprintf(full, sizeof full, "%s/%s", workdir, rel_path);
                                    if (!open_external_url(full)) {
                                        app_chrome_notify(app->chrome, ui,
                                                          "Could not open file externally.",
                                                          CUI_TONE_WARNING);
                                    }
                                    close_now = true;
                                }
                            } else if (draw_context_menu_item(ui, "fs-preview", CUI_ICON_FILE_TEXT,
                                                              "Open / Edit", false)) {
                                mcode_ui_open_file_preview(app, ui, workdir, rel_path);
                                close_now = true;
                            }
                            if (tree_diff_idx >= 0 &&
                                draw_context_menu_item(ui, "fs-diff", CUI_ICON_LAYERS,
                                                       "View Diff", false)) {
                                mcode_ui_open_diff_file(app, tree_diff_idx);
                                close_now = true;
                            }
                        }
                        {
                            bool is_img = !app->file_ctx_is_dir && mcode_image_has_supported_ext(rel_path);
                            if (draw_context_menu_item(ui, "fs-send-chat", CUI_ICON_MESSAGE_SQUARE,
                                                       is_img ? "Attach to Chat" : "Mention in Chat",
                                                       false)) {
                                char full[MCODE_PATH_MAX + 512];
                                if (has_workdir && !ctx_remote) snprintf(full, sizeof full, "%s/%s", workdir, rel_path);
                                else snprintf(full, sizeof full, "%s", rel_path);
                                mcode_ui_send_path_to_chat(app, ui, full, 0, app->file_ctx_is_dir);
                                close_now = true;
                            }
                        }
                        if (has_workdir) {
                            draw_context_menu_sep(ui);
                            if (draw_context_menu_item(ui, "fs-rename", CUI_ICON_PENCIL,
                                                       "Rename...", false)) {
                                mcode_ui_open_fs_modal(app, MCODE_FS_MODAL_RENAME, workdir, rel_path);
                                close_now = true;
                            }
                            if (draw_context_menu_item_ex(ui, "fs-delete", CUI_ICON_TRASH_2,
                                                          "Delete", false, true)) {
                                char target[1][512];
                                snprintf(target[0], sizeof target[0], "%s", rel_path);
                                delete_file_tree_paths(app, ui, workdir, target, 1);
                                close_now = true;
                            }
                            if (!ctx_remote) {
                                draw_context_menu_sep(ui);
                                if (draw_context_menu_item(ui, "fs-reveal", CUI_ICON_FOLDER_OPEN,
                                                           app_reveal_in_file_manager_label(), false)) {
                                    char full[MCODE_PATH_MAX + 512];
                                    snprintf(full, sizeof full, "%s/%s", workdir, rel_path);
                                    reveal_in_file_manager(app, ui, full);
                                    close_now = true;
                                }
                                if (!tree_ext &&
                                    draw_context_menu_item(ui, "fs-editor", CUI_ICON_CODE,
                                                           ed_lbl, false)) {
                                    char full[MCODE_PATH_MAX + 512];
                                    snprintf(full, sizeof full, "%s/%s", workdir, rel_path);
                                    mcode_ui_open_in_editor(app, ui, full, workdir, 0, app->file_ctx_is_dir);
                                    close_now = true;
                                }
                                if (!tree_ext &&
                                    draw_context_menu_item(ui, "fs-ext", CUI_ICON_EXTERNAL_LINK,
                                                           "Open Externally", false)) {
                                    char full[MCODE_PATH_MAX + 512];
                                    snprintf(full, sizeof full, "%s/%s", workdir, rel_path);
                                    if (!open_external_url(full)) {
                                        app_chrome_notify(app->chrome, ui,
                                                          "Could not open file externally.",
                                                          CUI_TONE_WARNING);
                                    }
                                    close_now = true;
                                }
                            }
                            if (has_rel) {
                                draw_context_menu_sep(ui);
                                if (draw_context_menu_item(ui, "fs-copy-path", CUI_ICON_COPY,
                                                           "Copy Path", false)) {
                                    char full[MCODE_PATH_MAX + 512];
                                    join_ctx_path(full, sizeof full, workdir, rel_path);
                                    cui_clipboard_set(ui, full);
                                    close_now = true;
                                }
                                if (draw_context_menu_item(ui, "fs-copy-rel", CUI_ICON_COPY,
                                                           "Copy Relative Path", false)) {
                                    cui_clipboard_set(ui, rel_path);
                                    close_now = true;
                                }
                            }
                        }
                    }
                } else if (app->file_ctx_kind == MCODE_FILE_CTX_CHANGE) {
                    if (draw_context_menu_item(ui, "chg-diff", CUI_ICON_LAYERS, "View Diff", false)) {
                        if (app->file_ctx_index >= 0 && app->file_ctx_index < app->git_file_count) {
                            mcode_ui_open_diff_file(app, app->file_ctx_index);
                        }
                        close_now = true;
                    }
                    if (chg_can_open) {
                        if (draw_context_menu_item(ui, "chg-open", CUI_ICON_FILE_TEXT, "Open / Edit File", false)) {
                            mcode_ui_open_file_preview(app, ui, workdir, rel_path);
                            close_now = true;
                        }
                    }
                    {
                        bool is_img = !app->file_ctx_is_deleted && mcode_image_has_supported_ext(rel_path);
                        if (draw_context_menu_item(ui, "chg-send-chat", CUI_ICON_MESSAGE_SQUARE,
                                                   is_img ? "Attach to Chat" : "Mention in Chat",
                                                   false)) {
                            char target[MCODE_PATH_MAX + 512];
                            if (has_workdir && !ctx_remote && !app->file_ctx_is_deleted) {
                                snprintf(target, sizeof target, "%s/%s", workdir, rel_path);
                            } else {
                                snprintf(target, sizeof target, "%s", rel_path);
                            }
                            mcode_ui_send_path_to_chat(app, ui, target, 0, false);
                            close_now = true;
                        }
                    }
                    if (has_workdir) {
                        draw_context_menu_sep(ui);
                        if (app->file_ctx_is_conflicted) {
                            if (draw_context_menu_item(ui, "chg-ours", CUI_ICON_CHECK,
                                                       "Resolve Using Ours", false)) {
                                if (ctx_remote) {
                                    (void)mcode_remote_git_action(app->remote, &app->file_ctx_remote,
                                                                  "resolve_conflict", rel_path,
                                                                  NULL, NULL, true, false, NULL, 0);
                                } else {
                                    char err[256] = "";
                                    if (mcode_git_resolve_conflict(workdir, rel_path, true, err, sizeof err)) {
                                        mcode_ui_refresh_workspace_git(app);
                                        app_chrome_notify(app->chrome, ui, "Resolved conflict using ours.", CUI_TONE_SUCCESS);
                                    } else if (err[0]) {
                                        app_chrome_notify(app->chrome, ui, err, CUI_TONE_DANGER);
                                    }
                                }
                                close_now = true;
                            }
                            if (draw_context_menu_item(ui, "chg-theirs", CUI_ICON_CHECK,
                                                       "Resolve Using Theirs", false)) {
                                if (ctx_remote) {
                                    (void)mcode_remote_git_action(app->remote, &app->file_ctx_remote,
                                                                  "resolve_conflict", rel_path,
                                                                  NULL, NULL, false, false, NULL, 0);
                                } else {
                                    char err[256] = "";
                                    if (mcode_git_resolve_conflict(workdir, rel_path, false, err, sizeof err)) {
                                        mcode_ui_refresh_workspace_git(app);
                                        app_chrome_notify(app->chrome, ui, "Resolved conflict using theirs.", CUI_TONE_SUCCESS);
                                    } else if (err[0]) {
                                        app_chrome_notify(app->chrome, ui, err, CUI_TONE_DANGER);
                                    }
                                }
                                close_now = true;
                            }
                        }
                        if (draw_context_menu_item(ui, "chg-stage",
                                                   app->file_ctx_is_staged ? CUI_ICON_MINUS : CUI_ICON_PLUS,
                                                   app->file_ctx_is_staged ? "Unstage Changes" : "Stage Changes",
                                                   false)) {
                            if (ctx_remote) {
                                (void)mcode_remote_git_action(app->remote, &app->file_ctx_remote,
                                                              app->file_ctx_is_staged ? "unstage" : "stage",
                                                              rel_path, NULL, NULL, false, false, NULL, 0);
                            } else {
                                char err[256] = "";
                                bool ok = app->file_ctx_is_staged
                                    ? mcode_git_unstage_file(workdir, rel_path, err, sizeof err)
                                    : mcode_git_stage_file(workdir, rel_path, err, sizeof err);
                                if (ok) {
                                    promote_project_for_workdir(app, workdir);
                                    mcode_ui_refresh_workspace_git(app);
                                } else if (err[0]) {
                                    app_chrome_notify(app->chrome, ui, err, CUI_TONE_DANGER);
                                }
                            }
                            close_now = true;
                        }
                        if (!app->file_ctx_is_staged) {
                            if (draw_context_menu_item(ui, "chg-discard", CUI_ICON_UNDO_2,
                                                       app->file_ctx_is_untracked ? "Delete Untracked File"
                                                                                  : "Discard File Changes",
                                                       false)) {
                                mcode_ui_open_discard_file_dialog(app, workdir, rel_path,
                                                                  app->file_ctx_is_untracked);
                                close_now = true;
                            }
                        }
                        if (chg_can_gitignore) {
                            if (draw_context_menu_item(ui, "chg-gitignore", CUI_ICON_EYE_OFF,
                                                       "Add to .gitignore", false)) {
                                if (ctx_remote) {
                                    if (!mcode_remote_git_action(app->remote, &app->file_ctx_remote,
                                                                 "add_to_gitignore", rel_path,
                                                                 NULL, NULL, false, false, NULL, 0)) {
                                        app_chrome_notify(app->chrome, ui,
                                                          "Remote machine is not connected.",
                                                          CUI_TONE_DANGER);
                                    }
                                } else {
                                    char err[256] = "";
                                    if (mcode_git_add_to_gitignore(workdir, rel_path, err, sizeof err)) {
                                        promote_project_for_workdir(app, workdir);
                                        mcode_ui_refresh_workspace_git(app);
                                        app_chrome_notify(app->chrome, ui,
                                                          "Added to .gitignore.",
                                                          CUI_TONE_SUCCESS);
                                    } else if (err[0]) {
                                        app_chrome_notify(app->chrome, ui, err, CUI_TONE_DANGER);
                                    }
                                }
                                close_now = true;
                            }
                        }
                        if (!app->file_ctx_is_deleted && !ctx_remote) {
                            if (draw_context_menu_item(ui, "chg-reveal", CUI_ICON_FOLDER_OPEN,
                                                       app_reveal_in_file_manager_label(), false)) {
                                char full[MCODE_PATH_MAX + 512];
                                snprintf(full, sizeof full, "%s/%s", workdir, rel_path);
                                reveal_in_file_manager(app, ui, full);
                                close_now = true;
                            }
                            if (draw_context_menu_item(ui, "chg-editor", CUI_ICON_CODE,
                                                       ed_lbl, false)) {
                                char full[MCODE_PATH_MAX + 512];
                                snprintf(full, sizeof full, "%s/%s", workdir, rel_path);
                                mcode_ui_open_in_editor(app, ui, full, workdir, 0, false);
                                close_now = true;
                            }
                            if (draw_context_menu_item(ui, "chg-ext", CUI_ICON_EXTERNAL_LINK,
                                                       "Open Externally", false)) {
                                char full[MCODE_PATH_MAX + 512];
                                snprintf(full, sizeof full, "%s/%s", workdir, rel_path);
                                if (!open_external_url(full)) {
                                    app_chrome_notify(app->chrome, ui,
                                                      "Could not open file externally.",
                                                      CUI_TONE_WARNING);
                                }
                                close_now = true;
                            }
                        }
                        if (has_rel) {
                            draw_context_menu_sep(ui);
                            if (draw_context_menu_item(ui, "chg-copy-path", CUI_ICON_COPY,
                                                       "Copy Path", false)) {
                                char full[MCODE_PATH_MAX + 512];
                                join_ctx_path(full, sizeof full, workdir, rel_path);
                                cui_clipboard_set(ui, full);
                                close_now = true;
                            }
                            if (draw_context_menu_item(ui, "chg-copy-rel", CUI_ICON_COPY,
                                                       "Copy Relative Path", false)) {
                                cui_clipboard_set(ui, rel_path);
                                close_now = true;
                            }
                        }
                    }
                } else if (app->file_ctx_kind == MCODE_FILE_CTX_FILES_HDR) {
                    if (has_workdir) {
                        if (draw_context_menu_item(ui, "exp-hdr-nf", CUI_ICON_PLUS,
                                                   "New File...", false)) {
                            mcode_ui_open_fs_modal(app, MCODE_FS_MODAL_NEW_FILE, workdir, "");
                            close_now = true;
                        }
                        if (draw_context_menu_item(ui, "exp-hdr-nd", CUI_ICON_FOLDER,
                                                   "New Folder...", false)) {
                            mcode_ui_open_fs_modal(app, MCODE_FS_MODAL_NEW_FOLDER, workdir, "");
                            close_now = true;
                        }
                        if (!ctx_remote) {
                            if (draw_context_menu_item(ui, "exp-hdr-reveal", CUI_ICON_FOLDER_OPEN,
                                                       app_reveal_in_file_manager_label(), false)) {
                                reveal_in_file_manager(app, ui, workdir);
                                close_now = true;
                            }
                            if (draw_context_menu_item(ui, "exp-hdr-editor", CUI_ICON_CODE,
                                                       ed_lbl, false)) {
                                mcode_ui_open_in_editor(app, ui, workdir, workdir, 0, true);
                                close_now = true;
                            }
                        }
                        if (draw_context_menu_item(ui, "exp-hdr-copy-path", CUI_ICON_COPY,
                                                   "Copy Path", false)) {
                            cui_clipboard_set(ui, workdir);
                            close_now = true;
                        }
                        draw_context_menu_sep(ui);
                    }
                    if (draw_context_menu_item(ui, "exp-hdr-col", CUI_ICON_MINIMIZE_2,
                                               "Collapse All", false)) {
                        mcode_file_tree_collapse_all(&app->file_tree);
                        close_now = true;
                    }
                    if (draw_context_menu_item(ui, "exp-hdr-ref", CUI_ICON_REFRESH_CW,
                                               "Refresh", false)) {
                        mcode_app_action_refresh_diff(ui, app);
                        close_now = true;
                    }
                } else if (app->file_ctx_kind == MCODE_FILE_CTX_CHAT &&
                           app->file_ctx_is_image && app->file_ctx_remote.worker_id[0]) {
                    const char *rem_p = app->file_ctx_remote_path[0] ? app->file_ctx_remote_path : full_path;
                    const char *lbl = app->file_ctx_label[0] ? app->file_ctx_label : NULL;
                    if (draw_context_menu_item(ui, "chat-preview", CUI_ICON_MAXIMIZE_2, "Preview Image", false)) {
                        if (full_path[0]) mcode_ui_open_image_lightbox(app, full_path, lbl);
                        else mcode_ui_open_remote_image_lightbox(app, &app->file_ctx_remote, rem_p, lbl);
                        close_now = true;
                    }
                    if (full_path[0] &&
                        draw_context_menu_item(ui, "chat-ext", CUI_ICON_EXTERNAL_LINK, "Open Externally", false)) {
                        cui_app_open_url(full_path);
                        close_now = true;
                    }
                    draw_context_menu_sep(ui);
                    if (draw_context_menu_item(ui, "chat-copy-path", CUI_ICON_COPY, "Copy Path", false)) {
                        cui_clipboard_set(ui, rem_p);
                        close_now = true;
                    }
                } else if (app->file_ctx_kind == MCODE_FILE_CTX_CHAT && full_path[0]) {
                    if (!app->file_ctx_is_dir) {
                        if (app->file_ctx_is_image) {
                            if (draw_context_menu_item(ui, "chat-preview", CUI_ICON_MAXIMIZE_2,
                                                       "Preview Image", false)) {
                                mcode_ui_open_image_lightbox(
                                    app, full_path,
                                    app->file_ctx_label[0] ? app->file_ctx_label : NULL);
                                close_now = true;
                            }
                        } else if (chat_ext) {
                            if (draw_context_menu_item(ui, "chat-ext", CUI_ICON_EXTERNAL_LINK,
                                                       "Open Externally", false)) {
                                if (!open_external_url(full_path)) {
                                    app_chrome_notify(app->chrome, ui,
                                                      "Could not open file externally.",
                                                      CUI_TONE_WARNING);
                                }
                                close_now = true;
                            }
                        } else {
                            if (draw_context_menu_item(ui, "chat-open", CUI_ICON_FILE_TEXT,
                                                       "Open / Edit", false)) {
                                if (open_chat_file_in_editor(app, ui, full_path, workdir, rel_path,
                                                             app->file_ctx_line) ==
                                    MCODE_OPEN_FILE_UNPREVIEWABLE) {
                                    if (!open_external_url(full_path)) {
                                        app_chrome_notify(app->chrome, ui,
                                                          "Could not open file externally.",
                                                          CUI_TONE_WARNING);
                                    }
                                }
                                close_now = true;
                            }
                        }
                        if (tree_diff_idx >= 0 &&
                            draw_context_menu_item(ui, "chat-diff", CUI_ICON_LAYERS,
                                                   "View Diff", false)) {
                            mcode_ui_open_diff_file(app, tree_diff_idx);
                            close_now = true;
                        }
                    }
                    {
                        bool is_img = !app->file_ctx_is_dir && app->file_ctx_line <= 0 &&
                                      (app->file_ctx_is_image || mcode_image_has_supported_ext(full_path));
                        if (draw_context_menu_item(ui, "chat-send-chat", CUI_ICON_MESSAGE_SQUARE,
                                                   is_img ? "Attach to Chat" : "Mention in Chat",
                                                   false)) {
                            mcode_ui_send_path_to_chat(app, ui, full_path,
                                                       app->file_ctx_line, app->file_ctx_is_dir);
                            close_now = true;
                        }
                    }
                    draw_context_menu_sep(ui);
                    if (draw_context_menu_item(ui, "chat-reveal", CUI_ICON_FOLDER_OPEN,
                                               app_reveal_in_file_manager_label(), false)) {
                        reveal_in_file_manager(app, ui, full_path);
                        close_now = true;
                    }
                    if (!chat_ext &&
                        draw_context_menu_item(ui, "chat-editor", CUI_ICON_CODE,
                                               ed_lbl, false)) {
                        mcode_ui_open_in_editor(app, ui, full_path, workdir,
                                                app->file_ctx_line, app->file_ctx_is_dir);
                        close_now = true;
                    }
                    if (!chat_ext &&
                        draw_context_menu_item(ui, "chat-ext", CUI_ICON_EXTERNAL_LINK,
                                               "Open Externally", false)) {
                        if (!open_external_url(full_path)) {
                            app_chrome_notify(app->chrome, ui, "Could not open file externally.", CUI_TONE_WARNING);
                        }
                        close_now = true;
                    }
                    draw_context_menu_sep(ui);
                    if (draw_context_menu_item(ui, "chat-copy-path", CUI_ICON_COPY,
                                               "Copy Path", false)) {
                        cui_clipboard_set(ui, full_path);
                        close_now = true;
                    }
                    if (has_rel &&
                        draw_context_menu_item(ui, "chat-copy-rel", CUI_ICON_COPY,
                                               "Copy Relative Path", false)) {
                        cui_clipboard_set(ui, rel_path);
                        close_now = true;
                    }
                } else if (app->file_ctx_kind == MCODE_FILE_CTX_EDITOR && editor_ctx_tab) {
                    /* Snapshot fields before actions that may close/shift app->tabs[]. */
                    mcode_tab_kind ed_kind = editor_ctx_tab->kind;
                    int ed_line = editor_ctx_tab->editor_line;
                    char ed_commit_hash[64];
                    snprintf(ed_commit_hash, sizeof ed_commit_hash, "%s", editor_ctx_tab->commit_hash);
                    const char *send_lbl = editor_ctx_has_sel
                        ? "Send Selection to Chat"
                        : (ed_kind == MCODE_TAB_COMMIT
                               ? "Mention Commit in Chat"
                               : "Mention File in Chat");
                    if (draw_context_menu_item(ui, "ed-send-chat", CUI_ICON_MESSAGE_SQUARE,
                                               send_lbl, false)) {
                        send_inspector_tab_to_chat(app, ui, editor_ctx_tab);
                        editor_ctx_tab = NULL;
                        close_now = true;
                    }
                    if (editor_ctx_has_sel &&
                        draw_context_menu_item(ui, "ed-copy", CUI_ICON_COPY, "Copy", false)) {
                        if (editor_ctx_tab) copy_editor_selection_to_clipboard(ui, editor_ctx_tab);
                        close_now = true;
                    }
                    if (ed_kind == MCODE_TAB_FILE && has_workdir && (!ctx_remote || has_rel)) {
                        draw_context_menu_sep(ui);
                        if (!ctx_remote &&
                            draw_context_menu_item(ui, "ed-open-ext", CUI_ICON_CODE,
                                                   ed_lbl, false)) {
                            char full[MCODE_PATH_MAX + 512];
                            join_ctx_path(full, sizeof full, workdir, rel_path);
                            mcode_ui_open_in_editor(app, ui, full, workdir, ed_line, false);
                            close_now = true;
                        }
                        if (has_rel &&
                            draw_context_menu_item(ui, "ed-copy-path", CUI_ICON_COPY,
                                                   "Copy Path", false)) {
                            char full[MCODE_PATH_MAX + 512];
                            join_ctx_path(full, sizeof full, workdir, rel_path);
                            cui_clipboard_set(ui, full);
                            close_now = true;
                        }
                        if (has_rel &&
                            draw_context_menu_item(ui, "ed-copy-rel", CUI_ICON_COPY,
                                                   "Copy Relative Path", false)) {
                            cui_clipboard_set(ui, rel_path);
                            close_now = true;
                        }
                    } else if (ed_kind == MCODE_TAB_COMMIT && ed_commit_hash[0]) {
                        draw_context_menu_sep(ui);
                        if (draw_context_menu_item(ui, "ed-copy-hash", CUI_ICON_COPY,
                                                   "Copy Commit Hash", false)) {
                            cui_clipboard_set(ui, ed_commit_hash);
                            app_chrome_notify(app->chrome, ui, "Copied commit hash.", CUI_TONE_INFO);
                            close_now = true;
                        }
                    }
                } else if (app->file_ctx_kind == MCODE_FILE_CTX_TERM && term_ctx) {
                    bool has_sel = cui_vterm_has_selection(term_ctx);
                    if (draw_context_menu_item(ui, "term-copy", CUI_ICON_COPY,
                                               "Copy", !has_sel)) {
                        char *sel = cui_vterm_copy_selection(term_ctx);
                        if (sel) {
                            cui_clipboard_set(ui, sel);
                            free(sel);
                            cui_vterm_clear_selection(term_ctx);
                        }
                        app->term_want_focus = true;
                        close_now = true;
                    }
                    if (draw_context_menu_item(ui, "term-send-chat", CUI_ICON_MESSAGE_SQUARE,
                                               "Send to Chat", !has_sel)) {
                        char *sel = cui_vterm_copy_selection(term_ctx);
                        if (sel && !mcode_ui_str_is_blank(sel)) {
                            const char *start = sel;
                            for (;;) {
                                const char *p = start;
                                while (*p == ' ' || *p == '\t' || *p == '\r') p++;
                                if (*p == '\n') { start = p + 1; continue; }
                                break;
                            }
                            if (mcode_ui_send_snippet_to_chat(app, ui, "Terminal output:", "",
                                                              start, strlen(start),
                                                              "Sent terminal output to chat.")) {
                                cui_vterm_clear_selection(term_ctx);
                            }
                        } else if (app->chrome) {
                            app_chrome_notify(app->chrome, ui,
                                              "Select text in the terminal first.", CUI_TONE_INFO);
                        }
                        free(sel);
                        close_now = true;
                    }
                    if (draw_context_menu_item(ui, "term-paste", CUI_ICON_CLIPBOARD,
                                               "Paste", false)) {
                        const char *clip = cui_clipboard_get(ui);
                        if (clip && clip[0]) cui_vterm_paste(term_ctx, clip);
                        app->term_want_focus = true;
                        close_now = true;
                    }
                    if (draw_context_menu_item(ui, "term-selall", CUI_ICON_SQUARE_CHECK,
                                               "Select All", false)) {
                        cui_vterm_select_all(term_ctx);
                        app->term_want_focus = true;
                        close_now = true;
                    }
                    draw_context_menu_sep(ui);
                    if (draw_context_menu_item(ui, "term-new", CUI_ICON_PLUS,
                                               "New Terminal Tab",
                                               !mcode_ui_can_add_terminal_tab(app, app->file_ctx_label, workdir))) {
                        mcode_ui_add_terminal_tab(app, workdir, app->file_ctx_label);
                        close_now = true;
                    }
                    if (draw_context_menu_item(ui, "term-find", CUI_ICON_SEARCH,
                                               "Find...", false)) {
                        app->term_search_open = true;
                        app->term_search_want_focus = true;
                        close_now = true;
                    }
                    if (draw_context_menu_item(ui, "term-clear", CUI_ICON_TRASH_2,
                                               "Clear", false)) {
                        cui_vterm_clear(term_ctx, true);
                        app->term_want_focus = true;
                        close_now = true;
                    }
                } else if (app->file_ctx_kind == MCODE_FILE_CTX_TAB && tab_ctx_idx >= 0) {
                    int target_tab_id = app->file_ctx_index;
                    bool has_other_tabs = (app->tab_count > 1);
                    if (draw_context_menu_item(ui, "tab-close", CUI_ICON_X,
                                               "Close", false)) {
                        mcode_ui_request_close_tab(app, tab_ctx_idx);
                        close_now = true;
                    }
                    if (draw_context_menu_item(ui, "tab-close-others", CUI_ICON_X,
                                               "Close Other Tabs", !has_other_tabs)) {
                        mcode_ui_request_close_other_tabs(app, target_tab_id);
                        close_now = true;
                    }
                    if (draw_context_menu_item(ui, "tab-close-all", CUI_ICON_CIRCLE_X,
                                               "Close All", false)) {
                        mcode_ui_request_close_all_tabs(app);
                        close_now = true;
                    }
                    if (tab_ctx_can_reveal || tab_ctx_has_path) {
                        draw_context_menu_sep(ui);
                        if (tab_ctx_can_reveal &&
                            draw_context_menu_item(ui, "tab-reveal", CUI_ICON_FOLDER_OPEN,
                                                   app_reveal_in_file_manager_label(), false)) {
                            char full[MCODE_PATH_MAX + 512];
                            join_ctx_path(full, sizeof full, workdir, rel_path);
                            reveal_in_file_manager(app, ui, full);
                            close_now = true;
                        }
                        if (tab_ctx_has_path) {
                            if (draw_context_menu_item(ui, "tab-copy-path", CUI_ICON_COPY,
                                                       "Copy Path", false)) {
                                char full[MCODE_PATH_MAX + 512];
                                join_ctx_path(full, sizeof full, workdir, rel_path);
                                cui_clipboard_set(ui, full);
                                close_now = true;
                            }
                            if (draw_context_menu_item(ui, "tab-copy-rel", CUI_ICON_COPY,
                                                       "Copy Relative Path", false)) {
                                cui_clipboard_set(ui, rel_path);
                                close_now = true;
                            }
                        }
                    }
                } else if (app->file_ctx_kind == MCODE_FILE_CTX_LOGCAT) {
                    if (draw_context_menu_item(ui, "lc-copy", CUI_ICON_COPY,
                                               "Copy", !lc_has_sel)) {
                        mcode_ui_android_logcat_ctx_action(app, ui, MCODE_LOGCAT_CTX_COPY);
                        close_now = true;
                    }
                    if (draw_context_menu_item(ui, "lc-send-chat", CUI_ICON_MESSAGE_SQUARE,
                                               lc_has_sel ? "Send to Chat" : "Send Logs to Chat",
                                               lc_vis_count <= 0)) {
                        mcode_ui_android_logcat_ctx_action(app, ui, MCODE_LOGCAT_CTX_SEND_CHAT);
                        close_now = true;
                    }
                    if (lc_has_crash &&
                        draw_context_menu_item(ui, "lc-send-crash", CUI_ICON_BUG,
                                               "Send Last Crash", false)) {
                        mcode_ui_android_logcat_ctx_action(app, ui, MCODE_LOGCAT_CTX_SEND_CRASH);
                        close_now = true;
                    }
                    if (draw_context_menu_item(ui, "lc-selall", CUI_ICON_SQUARE_CHECK,
                                               "Select All", lc_vis_count <= 0)) {
                        mcode_ui_android_logcat_ctx_action(app, ui, MCODE_LOGCAT_CTX_SELECT_ALL);
                        close_now = true;
                    }
                    draw_context_menu_sep(ui);
                    if (lc_has_sel &&
                        draw_context_menu_item(ui, "lc-clear-sel", CUI_ICON_X,
                                               "Clear Selection", false)) {
                        mcode_ui_android_logcat_ctx_action(app, ui, MCODE_LOGCAT_CTX_CLEAR_SEL);
                        close_now = true;
                    }
                    if (draw_context_menu_item(ui, "lc-clear", CUI_ICON_TRASH_2,
                                               "Clear Logcat", lc_total_count <= 0)) {
                        mcode_ui_android_logcat_ctx_action(app, ui, MCODE_LOGCAT_CTX_CLEAR_LOGCAT);
                        close_now = true;
                    }
                }
            }
        }
    }

    if (close_now) {
        app->file_ctx_open = false;
    }
}

/* ---- Center Workspace Main (Chat + On-Demand Diff / File Inspector) ---- */

static uint64_t fnv1a_hash_str(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)s; p && *p; ++p) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    return h;
}

static void extract_diff_img_ref(const mcode_inspector_tab *tab, const char *cache_dir,
                                 uint64_t h, const char *ext, const char *tag,
                                 const char *prefix1, const char *prefix2,
                                 char *out_path, size_t out_cap) {
    char dest[MCODE_PATH_MAX], spec[600];
    snprintf(dest, sizeof dest, "%s/%s-%016llx-%u%s",
             cache_dir, tag, (unsigned long long)h, tab->img_diff_gen, ext);
    snprintf(spec, sizeof spec, "%s%s", prefix1, tab->rel_path);
    bool got = mcode_git_extract_ref_to_file(tab->workdir, spec, dest, 16 * 1024 * 1024);
    if (!got && prefix2) {
        snprintf(spec, sizeof spec, "%s%s", prefix2, tab->rel_path);
        got = mcode_git_extract_ref_to_file(tab->workdir, spec, dest, 16 * 1024 * 1024);
    }
    if (got) snprintf(out_path, out_cap, "%s", dest);
}

static void prepare_image_diff_tab(mcode_app *app, mcode_inspector_tab *tab) {
    if (!app || !tab || tab->kind != MCODE_TAB_DIFF) return;
    uint64_t h1 = fnv1a_hash_str(tab->workdir);
    uint64_t h2 = fnv1a_hash_str(tab->rel_path);
    char key[128];
    snprintf(key, sizeof key, "%016llx-%016llx|%zu|%zu|%d|%s|%d|%u",
             (unsigned long long)h1, (unsigned long long)h2,
             strlen(tab->workdir), strlen(tab->rel_path),
             tab->staged ? 1 : 0, tab->diff_status,
             tab->diff_untracked ? 1 : 0, tab->img_diff_gen);
    if (strcmp(tab->img_loaded_key, key) == 0) return;

    snprintf(tab->img_loaded_key, sizeof tab->img_loaded_key, "%s", key);
    tab->img_old_path[0] = tab->img_path[0] = '\0';
    memset(&tab->img_old_view, 0, sizeof tab->img_old_view);
    memset(&tab->img_view, 0, sizeof tab->img_view);

    char cache_dir[MCODE_PATH_MAX] = "";
    if (app->state_path[0]) {
        char base[MCODE_PATH_MAX];
        snprintf(base, sizeof base, "%s", app->state_path);
        char *sl = strrchr(base, '/');
#ifdef _WIN32
        char *bs = strrchr(base, '\\');
        if (bs && (!sl || bs > sl)) sl = bs;
#endif
        if (sl) { *sl = '\0'; snprintf(cache_dir, sizeof cache_dir, "%s/cache/diff-img", base); }
    }
    if (!cache_dir[0]) {
#ifdef _WIN32
        const char *tmp = getenv("TEMP");
        if (!tmp || !tmp[0]) tmp = getenv("TMP");
        if (!tmp || !tmp[0]) tmp = ".";
        snprintf(cache_dir, sizeof cache_dir, "%s/mcode-diff-img", tmp);
#else
        const char *tmp = getenv("TMPDIR");
        if (!tmp || !tmp[0]) tmp = "/tmp";
        snprintf(cache_dir, sizeof cache_dir, "%s/mcode-diff-img", tmp);
#endif
    }

    const char *ext = strrchr(tab->rel_path, '.');
    if (!ext || strlen(ext) > 8) ext = ".png";
    uint64_t h = fnv1a_hash_str(key);

    if (tab->staged) {
        if (strcmp(tab->diff_status, "A") != 0) {
            extract_diff_img_ref(tab, cache_dir, h, ext, "old", "HEAD:", NULL,
                                 tab->img_old_path, sizeof tab->img_old_path);
        }
        if (strcmp(tab->diff_status, "D") != 0) {
            extract_diff_img_ref(tab, cache_dir, h, ext, "new", ":", NULL,
                                 tab->img_path, sizeof tab->img_path);
        }
    } else {
        if (!tab->diff_untracked) {
            extract_diff_img_ref(tab, cache_dir, h, ext, "old", ":", "HEAD:",
                                 tab->img_old_path, sizeof tab->img_old_path);
        }
        if (strcmp(tab->diff_status, "D") != 0) {
            snprintf(tab->img_path, sizeof tab->img_path, "%s/%s", tab->workdir, tab->rel_path);
        }
    }
}

static void draw_image_diff_pane(cui_ctx *ui, const char *badge, cui_tone tone,
                                 const mcode_image_cache_entry *img, bool loading,
                                 const char *empty_hdr, const char *empty_body,
                                 const char *id_tag, const char *path,
                                 cui_image_view *view) {
    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .gap = 6,
               .pad = 8, .radius = 8.0f, .border = 1.0f,
               .border_color = cui_color_of(ui, CUI_COLOR_BORDER), .bg = CUI_COLOR_SURFACE) {
        cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
            cui_badge(ui, badge, .tone = tone, .size = CUI_SIZE_SM);
            if (img) {
                char sz[32], meta[96];
                mcode_ui_format_file_size(img->file_size, sz, sizeof sz);
                snprintf(meta, sizeof meta, "%d × %d px · %s", img->width, img->height, sz);
                cui_text(ui, meta, .font = CUI_FONT_MONO, .size = 11.0f,
                         .color = CUI_COLOR_TEXT_MUTED, .tabular = true);
            } else {
                cui_text(ui, loading ? "Loading remote image..." : empty_hdr,
                         .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED);
            }
        }
        if (img && img->tex) {
            cui_push_id(ui, id_tag);
            cui_push_id(ui, path);
            if (cui_get_rect(ui, cui_make_id(ui, "viewer")).w <= 0.0f) cui_request_redraw(ui);
            cui_image_viewer(ui, "viewer", img->tex, img->width, img->height,
                             view, .width = CUI_FILL, .height = CUI_FILL, .checkerboard = true);
            cui_pop_id(ui);
            cui_pop_id(ui);
        } else if (loading) {
            cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
                       .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER, .gap = 8) {
                cui_spinner(ui, 18.0f);
                cui_muted(ui, "Loading remote image...");
            }
        } else {
            cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
                       .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                cui_icon(ui, CUI_ICON_IMAGE, 24, CUI_COLOR_TEXT_MUTED);
                cui_muted(ui, empty_body);
            }
        }
    }
}

static void draw_visual_image_diff(mcode_app *app, cui_ctx *ui, mcode_inspector_tab *tab) {
    bool old_loading = false, new_loading = false;
    if (mcode_remote_ws_is_set(&tab->remote)) {
        const mcode_remote_worker *w = app->remote
            ? mcode_remote_find_worker(app->remote, tab->remote.worker_id) : NULL;
        if (!w || !w->online || !w->state_synced || !w->supports_image_rpc) {
            cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
                       .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                       .pad = 24, .gap = 10) {
                cui_icon(ui, CUI_ICON_IMAGE, 28, CUI_COLOR_TEXT_MUTED);
                cui_text(ui, tab->title, .font = CUI_FONT_MEDIUM, .size = 14.0f);
                cui_muted(ui, (!w || !w->online) ? "Remote machine is not connected."
                                                 : "Visual image diff requires an updated remote worker.");
            }
            return;
        }
        bool want_old = tab->staged ? (strcmp(tab->diff_status, "A") != 0) : !tab->diff_untracked;
        bool want_new = (strcmp(tab->diff_status, "D") != 0);
        const char *old_ref = tab->staged ? "HEAD" : ":|HEAD";
        const char *new_ref = tab->staged ? ":" : NULL;
        char key[160];
        snprintf(key, sizeof key, "rem|%s|%s|%d|%s|%d|%u", tab->remote.worker_id, tab->rel_path,
                 tab->staged ? 1 : 0, tab->diff_status, tab->diff_untracked ? 1 : 0, tab->img_diff_gen);
        if (strcmp(tab->img_loaded_key, key) != 0) {
            snprintf(tab->img_loaded_key, sizeof tab->img_loaded_key, "%s", key);
            tab->img_old_path[0] = tab->img_path[0] = '\0';
            memset(&tab->img_old_view, 0, sizeof tab->img_old_view);
            memset(&tab->img_view, 0, sizeof tab->img_view);
            if (want_old) mcode_ui_worker_image_invalidate(app, &tab->remote, tab->rel_path, old_ref);
            if (want_new) mcode_ui_worker_image_invalidate(app, &tab->remote, tab->rel_path, new_ref);
        }
        if (want_old) {
            (void)mcode_ui_resolve_worker_image(app, &tab->remote, tab->rel_path, old_ref,
                                                tab->img_old_path, sizeof tab->img_old_path, &old_loading);
        } else tab->img_old_path[0] = '\0';
        if (want_new) {
            (void)mcode_ui_resolve_worker_image(app, &tab->remote, tab->rel_path, new_ref,
                                                tab->img_path, sizeof tab->img_path, &new_loading);
        } else tab->img_path[0] = '\0';
        if (old_loading || new_loading) cui_request_wakeup(ui, 0.05f);
    } else {
        prepare_image_diff_tab(app, tab);
    }
    mcode_image_cache_entry old_copy;
    bool has_old = false;
    if (tab->img_old_path[0]) {
        const mcode_image_cache_entry *o = mcode_ui_image_get(app, ui, tab->img_old_path);
        if (o) { old_copy = *o; has_old = true; }
    }
    const mcode_image_cache_entry *new_img = tab->img_path[0]
        ? mcode_ui_image_get(app, ui, tab->img_path) : NULL;

    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .pad = 8, .gap = 8) {
        cui_row(ui, .width = CUI_FILL, .height = CUI_FILL, .gap = 10, .align = CUI_ALIGN_STRETCH) {
            draw_image_diff_pane(ui, "Before", CUI_TONE_DANGER, has_old ? &old_copy : NULL,
                                 old_loading, "New image (not in base)", "No previous version",
                                 "img-diff-old", tab->img_old_path, &tab->img_old_view);
            draw_image_diff_pane(ui, "After", CUI_TONE_SUCCESS, new_img,
                                 new_loading, "Image deleted", "Removed in working tree",
                                 "img-diff-new", tab->img_path, &tab->img_view);
        }
    }
}

static int collect_editor_search_marks(const char *buf, const char *query,
                                       bool case_sensitive, bool use_regex,
                                       int active_line, int active_col,
                                       cui_text_mark *marks, int max_marks,
                                       int *out_active_start, int *out_active_end) {
    if (out_active_start) *out_active_start = 0;
    if (out_active_end) *out_active_end = 0;
    if (!buf || !query || !query[0] || !marks || max_marks <= 0) return 0;

    size_t blen = strlen(buf);
    size_t qlen = strlen(query);
    /* shortcut: skip per-frame scan on files > 1 MB, upgrade to cached marks if needed */
    if (blen == 0 || blen > 1024u * 1024u) return 0;
    if (!use_regex && qlen > blen) return 0;

    int rflags = case_sensitive ? 0 : CUI_REGEX_ICASE;
    int count = 0;
    int active_mark_idx = -1;
    bool active_exact = false;

    int line = 1;
    size_t pos = 0;
    while (pos <= blen) {
        const char *nl = memchr(buf + pos, '\n', blen - pos);
        size_t line_end = nl ? (size_t)(nl - buf) : blen;
        size_t clean_end = line_end;
        if (clean_end > pos && buf[clean_end - 1] == '\r') clean_end--;

        bool is_active_line = (active_line > 0 && line == active_line);
        bool reserve_slot = (active_line > 0 && line < active_line && max_marks > 1);
        int limit = reserve_slot ? (max_marks - 1) : max_marks;

        if (count < limit || is_active_line) {
            size_t llen = clean_end - pos;
            size_t lpos = 0;
            while (lpos < llen) {
                int mstart = -1, mend = -1;
                if (use_regex) {
                    cui_regex_match rm;
                    const char *rerr = NULL;
                    int r = cui_regex_search(query, rflags, buf + pos, (int)llen,
                                             (int)lpos, &rm, &rerr);
                    if (r < 0) return 0;
                    if (r == 0) break;
                    mstart = rm.start;
                    mend = rm.end;
                    lpos = (mend > mstart) ? (size_t)mend : (size_t)mstart + 1;
                    if (mend <= mstart) continue;
                } else {
                    size_t found = llen;
                    if (case_sensitive) {
                        for (size_t k = lpos; k + qlen <= llen; ) {
                            const char *hit = memchr(buf + pos + k, query[0], llen - qlen - k + 1);
                            if (!hit) break;
                            size_t idx = (size_t)(hit - (buf + pos));
                            if (qlen == 1 || memcmp(hit + 1, query + 1, qlen - 1) == 0) {
                                found = idx;
                                break;
                            }
                            k = idx + 1;
                        }
                    } else {
                        for (size_t k = lpos; k + qlen <= llen; ++k) {
                            size_t j = 0;
                            while (j < qlen &&
                                   tolower((unsigned char)buf[pos + k + j]) ==
                                   tolower((unsigned char)query[j])) {
                                ++j;
                            }
                            if (j == qlen) { found = k; break; }
                        }
                    }
                    if (found >= llen) break;
                    mstart = (int)found;
                    mend = (int)(found + qlen);
                    lpos = (size_t)mend;
                }

                int abs_start = (int)(pos + (size_t)mstart);
                int abs_end = (int)(pos + (size_t)mend);
                bool take_active = false;
                if (is_active_line) {
                    int col1 = mstart + 1;
                    if (active_col > 1 && col1 == active_col) {
                        take_active = true;
                        active_exact = true;
                    } else if (!active_exact && active_mark_idx < 0) {
                        take_active = true;
                    }
                }

                if (take_active && active_mark_idx >= 0) {
                    marks[active_mark_idx].color = 5;
                }

                if (count < limit || (take_active && count < max_marks)) {
                    if (take_active) {
                        active_mark_idx = count;
                        if (out_active_start) *out_active_start = abs_start;
                        if (out_active_end) *out_active_end = abs_end;
                    }
                    marks[count++] = (cui_text_mark){
                        .start = abs_start,
                        .end = abs_end,
                        .color = take_active ? 2 : 5,
                    };
                } else if (take_active) {
                    if (out_active_start) *out_active_start = abs_start;
                    if (out_active_end) *out_active_end = abs_end;
                    if (active_mark_idx >= 0) {
                        marks[active_mark_idx] = (cui_text_mark){
                            .start = abs_start,
                            .end = abs_end,
                            .color = 2,
                        };
                    }
                }
            }
        }

        if (!nl) break;
        pos = line_end + 1;
        line++;
        if (count >= max_marks && (active_line <= 0 || line > active_line)) break;
    }
    return count;
}

static cui_code_editor_result draw_code_editor_pane(mcode_app *app, cui_ctx *ui,
                                                    mcode_inspector_tab *tab,
                                                    const char *id, const char *lang,
                                                    bool read_only, float font_size) {
    static char s_empty_buf[2] = "";
    char *buf = tab->text ? tab->text : s_empty_buf;
    size_t cap = tab->text ? tab->buf_cap : sizeof s_empty_buf;
    /* Protect Cmd+Shift+G (Project Search) from cui_code_editor's Cmd+G handler */
    if (!mcode_ui_any_modal_open(app) &&
        cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_G)) {
        cui_key_consume(ui, CUI_KEY_G);
        mcode_ui_open_project_search(app, ui);
    }

    cui_text_mark search_marks[256];
    int search_mark_count = 0;
    int active_line = 0, active_col = 0;
    int active_start = 0, active_end = 0;
    if (app->project_search_open &&
        app->project_search_last_query[0] != '\0' &&
        app->project_search_err[0] == '\0' &&
        tab->text != NULL &&
        strcmp(tab->workdir, app->project_search_root) == 0 &&
        mcode_remote_ws_eq(&tab->remote, &app->project_search_remote)) {
        if (app->project_search_selected >= 0 &&
            app->project_search_selected < app->project_search_hit_count) {
            const mcode_search_hit *sh = &app->project_search_hits[app->project_search_selected];
            if (strcmp(sh->rel_path, tab->rel_path) == 0) {
                active_line = sh->line;
                active_col = sh->col;
            }
        }
        search_mark_count = collect_editor_search_marks(
            buf, app->project_search_last_query,
            app->project_search_last_case, app->project_search_last_regex,
            active_line, active_col,
            search_marks, (int)(sizeof search_marks / sizeof search_marks[0]),
            &active_start, &active_end);
    }

    cui_push_id_int(ui, tab->id ? tab->id : 1);
    cui_push_id_int(ui, tab->reload_gen);
    bool ran_goto = false;
    if (tab->pending_goto_line > 0) {
        /* Wait until the editor has a measured viewport so goto centers in the real height. */
        cui_rect prev_r = cui_get_rect(ui, cui_make_id(ui, id));
        if (prev_r.w > 0.0f && prev_r.h > 0.0f) {
            if (active_end > active_start && active_line == tab->pending_goto_line) {
                cui_code_editor_select(ui, id, active_start, active_end);
            } else {
                cui_code_editor_goto(ui, id, tab->pending_goto_line, 1);
            }
            tab->pending_goto_line = 0;
            ran_goto = true;
        } else {
            cui_request_redraw(ui);
        }
    }
    cui_code_editor_result er = cui_code_editor(
        ui, id, buf, cap, .lang = lang, .read_only = read_only, .height = -1, .size = font_size,
        .marks = search_mark_count > 0 ? search_marks : NULL,
        .mark_count = search_mark_count);
    cui_id ed_id = cui_last_id(ui);
    if (ran_goto && app->project_search_restore_focus != 0) {
        if (app->project_search_open && app->project_search_active) {
            cui_set_focus(ui, app->project_search_restore_focus);
        }
        app->project_search_restore_focus = 0;
    }
    tab->editor_cursor = er.cursor;
    tab->editor_anchor = er.anchor;
    tab->editor_line = er.line;
    if (!mcode_ui_any_modal_open(app) && cui_mouse_clicked(ui, CUI_MOUSE_RIGHT) &&
        rect_contains(cui_get_rect(ui, ed_id), cui_mouse_pos(ui))) {
        open_file_context_menu(app, ui, MCODE_FILE_CTX_EDITOR, tab->id,
                               false, false, false, false, false, false,
                               tab->workdir, tab->rel_path);
        app->file_ctx_remote = tab->remote;
    }
    /* Primary+F opens editor Find unless another text input or the terminal owns focus */
    if (!mcode_ui_any_modal_open(app) &&
        !mcode_ui_terminal_is_focused(app, ui) &&
        (er.focused || !cui_wants_keyboard(ui)) &&
        cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_F)) {
        cui_code_editor_find(ui, id, "");
        cui_key_consume(ui, CUI_KEY_F);
        cui_request_redraw(ui);
    }
    cui_pop_id(ui);
    cui_pop_id(ui);
    return er;
}

void mcode_ui_draw_workspace_main(mcode_app *app, cui_ctx *ui, mcode_thread *thread) {
    if (app->tab_count <= 0) {
        app->active_tab = -1;
        mcode_ui_draw_chat(app, ui, thread);
        return;
    }

    if (app->active_tab >= app->tab_count) {
        app->active_tab = app->tab_count - 1;
    }

    /* Keyboard shortcuts for active inspector tab: Primary+S save, Primary+W close tab */
    bool term_focused = mcode_ui_terminal_is_focused(app, ui);
    if (!mcode_ui_any_modal_open(app) && !term_focused &&
        app->active_tab >= 0 && app->active_tab < app->tab_count) {
        mcode_inspector_tab *at = &app->tabs[app->active_tab];
        if (at->kind == MCODE_TAB_FILE && !at->is_binary && !at->truncated &&
            cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_S)) {
            cui_key_consume(ui, CUI_KEY_S);
            mcode_ui_save_inspector_tab(app, ui, app->active_tab);
        } else if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_W)) {
            cui_key_consume(ui, CUI_KEY_W);
            mcode_ui_request_close_tab(app, app->active_tab);
            if (app->tab_count <= 0) {
                mcode_ui_draw_chat(app, ui, thread);
                return;
            }
        }
    }

    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    bool editor_focused = false;

    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
               .bg = CUI_COLOR_BACKGROUND, .gap = 0) {
        /* Row 1: Multi-tab strip: [Chat]  |  scrollable [tab 1 ×] [tab 2 ×] ... */
        int close_tab_idx = -1;
        int select_tab_idx = -1;
        cui_row(ui, .width = CUI_FILL, .height = CUI_PX(36),
                .pad_left = 10, .pad_right = 8, .gap = 5, .align = CUI_ALIGN_CENTER) {
            /* Chat tab */
            cui_id ctab_id = cui_make_id(ui, "ws-tab-chat");
            bool ctab_hov = !app->file_ctx_open &&
                            rect_contains(cui_get_rect(ui, ctab_id), cui_mouse_pos(ui));
            bool chat_active = (app->active_tab < 0);
            bool chat_clicked = cui_card_begin(ui, &(cui_card_opts){
                .id = "ws-tab-chat",
                .dir = CUI_ROW,
                .align = CUI_ALIGN_CENTER,
                .pad_x = 9,
                .pad_y = 4,
                .gap = 5,
                .hoverable = true,
                .radius = 6.0f,
                .border = chat_active ? 1.0f : -1.0f,
                .border_color = dark ? cui_color_of(ui, CUI_COLOR_BORDER) : cui_alpha(fg, 0.12f),
                .bg = chat_active
                    ? cui_color_of(ui, CUI_COLOR_SURFACE)
                    : (ctab_hov ? cui_alpha(fg, 0.06f) : CUI_RGBA(0x00000001u)),
            });
            cui_icon(ui, CUI_ICON_MESSAGE_SQUARE, 12.5f,
                     chat_active ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_MUTED);
            cui_text(ui, "Chat",
                     .font = chat_active ? CUI_FONT_MEDIUM : CUI_FONT_BODY,
                     .size = 12.0f,
                     .color = chat_active ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_SECONDARY,
                     .nowrap = true);
            cui_card_end(ui);
            if (chat_clicked && !app->file_ctx_open && !app->file_ctx_swallow_left) {
                app->active_tab = -1;
                mcode_ui_focus_composer(app, ui);
            }

            /* Horizontally scrollable inspector tabs */
            char tab_strip_id[48];
            mcode_ui_ws_scroll_id(app, "ws-tab-strip", tab_strip_id, sizeof tab_strip_id);
            cui_scroll(ui, .id = tab_strip_id, .width = CUI_FILL, .height = CUI_PX(34),
                       .horizontal = true, .fade_edges = true,
                       .fade_color = cui_color_of(ui, CUI_COLOR_BACKGROUND)) {
                cui_row(ui, .height = CUI_PX(34), .gap = 4, .align = CUI_ALIGN_CENTER) {
                    for (int ti = 0; ti < app->tab_count; ++ti) {
                        const mcode_inspector_tab *tab = &app->tabs[ti];
                        bool is_act = (ti == app->active_tab);
                        cui_push_id_int(ui, tab->id ? tab->id : (ti + 1));
                        cui_id tid = cui_make_id(ui, "ws-tab");
                        bool thov = !app->file_ctx_open &&
                                    rect_contains(cui_get_rect(ui, tid), cui_mouse_pos(ui));
                        cui_row(ui, .gap = 0, .radius = 6.0f, .align = CUI_ALIGN_CENTER,
                                .border = is_act ? 1.0f : 0.0f,
                                .border_color = dark ? cui_color_of(ui, CUI_COLOR_BORDER) : cui_alpha(fg, 0.12f),
                                .bg = is_act
                                    ? cui_color_of(ui, CUI_COLOR_SURFACE)
                                    : (thov ? cui_alpha(fg, 0.06f) : CUI_RGBA(0x00000001u))) {
                            bool tclk = cui_card_begin(ui, &(cui_card_opts){
                                .id = "ws-tab",
                                .dir = CUI_ROW,
                                .align = CUI_ALIGN_CENTER,
                                .pad_x = 7,
                                .pad_y = 4,
                                .gap = 5,
                                .hoverable = true,
                                .border = -1.0f,
                                .radius = 6.0f,
                                .bg = CUI_RGBA(0x00000001u),
                            });
                            bool tab_hot = cui_last_hovered(ui);
                            if (tab->kind == MCODE_TAB_COMMIT) {
                                cui_icon(ui, CUI_ICON_HISTORY, 12.0f, CUI_COLOR_TEXT_SECONDARY);
                            } else {
                                mcode_ui_draw_file_type_icon(ui, tab->title, false);
                            }
                            cui_text(ui, tab->title,
                                     .font = is_act ? CUI_FONT_MEDIUM : CUI_FONT_BODY,
                                     .size = 12.0f,
                                     .color = is_act ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_SECONDARY,
                                     .nowrap = true);
                            if (tab->kind == MCODE_TAB_FILE && tab->disk_changed) {
                                cui_icon(ui, CUI_ICON_TRIANGLE_ALERT, 11.0f, CUI_COLOR_WARNING);
                            } else if (tab->kind == MCODE_TAB_FILE && tab->dirty) {
                                cui_box(ui, .width = CUI_PX(6), .height = CUI_PX(6), .radius = 3.0f,
                                        .bg = CUI_COLOR_WARNING) {}
                            } else if (tab->kind == MCODE_TAB_DIFF) {
                                const char *st_lbl = display_git_status_letter(tab->diff_status,
                                                                               tab->diff_untracked);
                                cui_text(ui, st_lbl, .font = CUI_FONT_MEDIUM, .size = 10.5f,
                                         .color = color_for_git_status_char(ui, st_lbl[0]),
                                         .nowrap = true);
                            }
                            cui_card_end(ui);
                            if (!app->file_ctx_open) {
                                cui_tooltip(ui, tab->rel_path);
                            }
                            if (tclk && !app->file_ctx_open && !app->file_ctx_swallow_left) {
                                select_tab_idx = ti;
                            }

                            bool xhov = !app->file_ctx_open &&
                                        rect_contains(cui_get_rect(ui, cui_make_id(ui, "ws-tab-x")), cui_mouse_pos(ui));
                            if (draw_mini_icon_btn(ui, "ws-tab-x", CUI_ICON_X, 20.0f, 11.0f, 4.0f,
                                                   xhov, cui_alpha(fg, 0.12f), CUI_COLOR_FOREGROUND,
                                                   app->file_ctx_open ? NULL : "Close Tab") &&
                                !app->file_ctx_open && !app->file_ctx_swallow_left) {
                                close_tab_idx = ti;
                            }
                            bool x_hot = cui_last_hovered(ui);
                            if (!mcode_ui_any_modal_open(app) && (tab_hot || x_hot)) {
                                if (!app->file_ctx_open && cui_mouse_clicked(ui, CUI_MOUSE_MIDDLE)) {
                                    close_tab_idx = ti;
                                } else if (cui_mouse_clicked(ui, CUI_MOUSE_RIGHT)) {
                                    open_file_context_menu(app, ui, MCODE_FILE_CTX_TAB, tab->id,
                                                           false, false, tab->staged, false,
                                                           false, false, tab->workdir, tab->rel_path);
                                    app->file_ctx_remote = tab->remote;
                                }
                            }
                        }
                        cui_pop_id(ui);
                    }
                }
            }

            if (select_tab_idx >= 0 && select_tab_idx < app->tab_count) {
                app->active_tab = select_tab_idx;
                if (app->tabs[select_tab_idx].kind == MCODE_TAB_FILE) {
                    mcode_ui_sync_open_file_tabs(app, NULL);
                }
            }
            if (close_tab_idx >= 0) {
                mcode_ui_request_close_tab(app, close_tab_idx);
            }
        }
        cui_separator(ui);

        /* Row 2: Contextual toolbar & full path breadcrumb for the active inspector tab */
        mcode_inspector_tab *cur = (app->active_tab >= 0 && app->active_tab < app->tab_count)
            ? &app->tabs[app->active_tab] : NULL;
        if (cur) {
            cui_row(ui, .width = CUI_FILL, .height = CUI_PX(32),
                    .pad_x = 10, .gap = 6, .align = CUI_ALIGN_CENTER,
                    .bg = CUI_COLOR_SURFACE) {
                cui_text(ui, cur->rel_path, .font = CUI_FONT_MONO, .size = 11.5f,
                         .color = CUI_COLOR_TEXT_SECONDARY,
                         .width = CUI_FILL, .nowrap = true);
                cui_tooltip(ui, cur->rel_path);

                if (cur->kind == MCODE_TAB_DIFF) {
                    if (cur->staged) {
                        cui_badge(ui, "Staged", .tone = CUI_TONE_SUCCESS, .size = CUI_SIZE_SM);
                    }
                    bool is_img = mcode_image_has_supported_ext(cur->rel_path);
                    if (!is_img) {
                        draw_diff_line_stats(ui, NULL, cur->diff_added, cur->diff_removed);

                        static const char *const modes[] = { "Split", "Inline" };
                        int mode = app->store.diff_inline_mode ? 1 : 0;
                        if (cui_segmented(ui, "ws-diff-mode", modes, 2, &mode, .size = CUI_SIZE_SM)) {
                            app->store.diff_inline_mode = (mode == 1);
                            mcode_ui_mark_dirty(app);
                        }

                        int total_ch = cur->diff_change_count;
                        if (total_ch > 0) {
                            char hpos[24];
                            int cur_one = (cur->diff_change_idx >= 0 && cur->diff_change_idx < total_ch)
                                ? (cur->diff_change_idx + 1) : 1;
                            snprintf(hpos, sizeof hpos, "%d/%d", cur_one, total_ch);
                            cui_text(ui, hpos, .font = CUI_FONT_MONO, .size = 11.0f,
                                     .color = CUI_COLOR_TEXT_MUTED, .tabular = true, .nowrap = true);
                        }
                        cui_row(ui, .gap = 0, .align = CUI_ALIGN_CENTER) {
                            bool can_prev = (total_ch > 0 && cur->diff_change_idx > 0);
                            bool can_next = (total_ch > 0 && cur->diff_change_idx < total_ch - 1);
                            if (cui_icon_button(ui, CUI_ICON_ARROW_UP, .size = CUI_SIZE_SM,
                                                .variant = CUI_BUTTON_GHOST, .width = CUI_PX(24),
                                                .disabled = !can_prev,
                                                .tooltip = "Previous Change", .shortcut = "Alt Up")) {
                                if (cur->diff_change_idx > 0) cur->diff_change_idx--;
                            }
                            if (cui_icon_button(ui, CUI_ICON_ARROW_DOWN, .size = CUI_SIZE_SM,
                                                .variant = CUI_BUTTON_GHOST, .width = CUI_PX(24),
                                                .disabled = !can_next,
                                                .tooltip = "Next Change", .shortcut = "Alt Down")) {
                                if (cur->diff_change_idx < 0) cur->diff_change_idx = 0;
                                else if (cur->diff_change_idx < total_ch - 1) cur->diff_change_idx++;
                            }
                        }
                    }

                    if (strcmp(cur->diff_status, "D") != 0 && cur->workdir[0]) {
                        bool diff_is_binary = !is_img &&
                            (mcode_media_has_external_ext(cur->rel_path) ||
                             (cur->diff_new && strcmp(cur->diff_new, "[binary file]\n") == 0));
                        if (!diff_is_binary &&
                            cui_icon_button(ui, CUI_ICON_FILE_TEXT, .size = CUI_SIZE_SM,
                                            .variant = CUI_BUTTON_GHOST,
                                            .tooltip = "Open / Edit Full File")) {
                            char wd[MCODE_PATH_MAX], rp[512];
                            mcode_remote_ws_ref rem = cur->remote;
                            snprintf(wd, sizeof wd, "%s", cur->workdir);
                            snprintf(rp, sizeof rp, "%s", cur->rel_path);
                            mcode_ui_open_file_at_line_ex(app, ui, wd, &rem, rp, 0);
                            cur = (app->active_tab >= 0 && app->active_tab < app->tab_count)
                                ? &app->tabs[app->active_tab] : NULL;
                        }
                        if (cur && cur->workdir[0] && !mcode_remote_ws_is_set(&cur->remote)) {
                            char ed_tip[64];
                            mcode_ui_editor_action_label(app, ed_tip, sizeof ed_tip);
                            if (cui_icon_button(ui, CUI_ICON_CODE, .size = CUI_SIZE_SM,
                                                .variant = CUI_BUTTON_GHOST,
                                                .tooltip = ed_tip)) {
                                char full[MCODE_PATH_MAX + 512];
                                snprintf(full, sizeof full, "%s/%s", cur->workdir, cur->rel_path);
                                mcode_ui_open_in_editor(app, ui, full, cur->workdir, 0, false);
                            }
                        }
                    }
                    if (cur && cur->kind == MCODE_TAB_DIFF) {
                        if (cui_icon_button(ui, CUI_ICON_MESSAGE_SQUARE, .size = CUI_SIZE_SM,
                                            .variant = CUI_BUTTON_GHOST,
                                            .tooltip = "Mention File in Chat",
                                            .shortcut = MCODE_MOD_LABEL " L")) {
                            send_inspector_tab_to_chat(app, ui, cur);
                            cur = (app->active_tab >= 0 && app->active_tab < app->tab_count)
                                ? &app->tabs[app->active_tab] : NULL;
                        }
                    }
                    if (cur && cur->kind == MCODE_TAB_DIFF &&
                        cui_icon_button(ui, CUI_ICON_REFRESH_CW, .size = CUI_SIZE_SM,
                                        .variant = CUI_BUTTON_GHOST,
                                        .tooltip = "Refresh Diff",
                                        .shortcut = MCODE_MOD_LABEL " R")) {
                        mcode_app_action_refresh_diff(ui, app);
                    }
                } else if (cur->kind == MCODE_TAB_FILE) {
                    bool cur_is_rem = mcode_remote_ws_is_set(&cur->remote);
                    if (!cur->is_binary && !cur->truncated && !cur->remote_loading) {
                        if (cui_button(ui, "Save", .variant = cur->dirty ? CUI_BUTTON_PRIMARY : CUI_BUTTON_GHOST,
                                       .size = CUI_SIZE_SM, .icon = cur->remote_saving ? NULL : CUI_ICON_SAVE,
                                       .disabled = !cur->dirty || cur->remote_saving,
                                       .loading = cur->remote_saving,
                                       .tooltip = "Save File (" MCODE_MOD_LABEL "+S)")) {
                            mcode_ui_save_inspector_tab(app, ui, app->active_tab);
                            cur = (app->active_tab >= 0 && app->active_tab < app->tab_count)
                                ? &app->tabs[app->active_tab] : NULL;
                        }
                        if (cur && cur->kind == MCODE_TAB_FILE && cur->dirty && !cur->remote_saving) {
                            if (cui_icon_button(ui, CUI_ICON_UNDO_2, .size = CUI_SIZE_SM,
                                                .variant = CUI_BUTTON_GHOST,
                                                .tooltip = "Revert Unsaved Changes")) {
                                mcode_ui_reload_inspector_tab(app, ui, app->active_tab);
                                cur = (app->active_tab >= 0 && app->active_tab < app->tab_count)
                                    ? &app->tabs[app->active_tab] : NULL;
                            }
                        }
                    }
                    if (cur && cur->kind == MCODE_TAB_FILE &&
                        app->git_workdir[0] && strcmp(cur->workdir, app->git_workdir) == 0 &&
                        (cur_is_rem == mcode_remote_ws_is_set(&app->git_remote)) &&
                        (!cur_is_rem || mcode_remote_ws_eq(&cur->remote, &app->git_remote))) {
                        int diff_idx = find_diff_index_for_path(app, cur->rel_path);
                        if (diff_idx >= 0) {
                            if (cui_button(ui, "Diff", .variant = CUI_BUTTON_GHOST,
                                           .size = CUI_SIZE_SM, .icon = CUI_ICON_LAYERS)) {
                                mcode_ui_open_diff_file(app, diff_idx);
                                cur = (app->active_tab >= 0 && app->active_tab < app->tab_count)
                                    ? &app->tabs[app->active_tab] : NULL;
                            }
                        }
                    }
                    if (cur && cur->kind == MCODE_TAB_FILE) {
                        bool has_sel = (!cur->is_binary && cur->text &&
                                        cur->editor_cursor != cur->editor_anchor);
                        if (cui_button(ui, "Send to Chat",
                                       .variant = has_sel ? CUI_BUTTON_SECONDARY : CUI_BUTTON_GHOST,
                                       .size = CUI_SIZE_SM, .icon = CUI_ICON_MESSAGE_SQUARE,
                                       .tooltip = has_sel ? "Send Selection to Chat" : "Mention File in Chat",
                                       .shortcut = MCODE_MOD_LABEL " L")) {
                            send_inspector_tab_to_chat(app, ui, cur);
                            cur = (app->active_tab >= 0 && app->active_tab < app->tab_count)
                                ? &app->tabs[app->active_tab] : NULL;
                        }
                    }
                    if (cur && cur->kind == MCODE_TAB_FILE) {
                        cui_copy_button(ui, "ws-copy-path", cur->rel_path);
                        cui_tooltip(ui, "Copy Relative Path");
                        if (cur->workdir[0] && !cur_is_rem) {
                            char ed_tip[64];
                            mcode_ui_editor_action_label(app, ed_tip, sizeof ed_tip);
                            if (cui_icon_button(ui, CUI_ICON_CODE, .size = CUI_SIZE_SM,
                                                .variant = CUI_BUTTON_GHOST,
                                                .tooltip = ed_tip)) {
                                char full[MCODE_PATH_MAX + 512];
                                snprintf(full, sizeof full, "%s/%s", cur->workdir, cur->rel_path);
                                mcode_ui_open_in_editor(app, ui, full, cur->workdir, 0, false);
                            }
                            if (cui_icon_button(ui, CUI_ICON_EXTERNAL_LINK, .size = CUI_SIZE_SM,
                                                .variant = CUI_BUTTON_GHOST,
                                                .tooltip = "Open Externally")) {
                                char full[MCODE_PATH_MAX + 512];
                                snprintf(full, sizeof full, "%s/%s", cur->workdir, cur->rel_path);
                                cui_app_open_url(full);
                            }
                        }
                    }
                } else if (cur->kind == MCODE_TAB_COMMIT) {
                    bool has_sel = (cur->text && cur->editor_cursor != cur->editor_anchor);
                    if (cui_button(ui, "Send to Chat",
                                   .variant = has_sel ? CUI_BUTTON_SECONDARY : CUI_BUTTON_GHOST,
                                   .size = CUI_SIZE_SM, .icon = CUI_ICON_MESSAGE_SQUARE,
                                   .tooltip = has_sel ? "Send Selection to Chat" : "Mention Commit in Chat",
                                   .shortcut = MCODE_MOD_LABEL " L")) {
                        send_inspector_tab_to_chat(app, ui, cur);
                        cur = (app->active_tab >= 0 && app->active_tab < app->tab_count)
                            ? &app->tabs[app->active_tab] : NULL;
                    }
                    if (cur && cur->kind == MCODE_TAB_COMMIT) {
                        cui_copy_button(ui, "ws-copy-hash", cur->commit_hash);
                        cui_tooltip(ui, "Copy Commit Hash");
                    }
                }
            }
            cui_separator(ui);
        }

        /* Re-fetch active tab & thread after toolbar actions (which may open/close tabs or create a thread) */
        thread = mcode_store_selected_thread(&app->store);
        cur = (app->active_tab >= 0 && app->active_tab < app->tab_count)
            ? &app->tabs[app->active_tab] : NULL;
        if (!cur) {
            mcode_ui_draw_chat(app, ui, thread);
        } else if (cur->kind == MCODE_TAB_DIFF) {
            if (cur->diff_conflicted) {
                bool resolved_conflict = false;
                char c_wd[MCODE_PATH_MAX], c_rp[512];
                snprintf(c_wd, sizeof c_wd, "%s", cur->workdir);
                snprintf(c_rp, sizeof c_rp, "%s", cur->rel_path);
                cui_row(ui, .width = CUI_FILL, .pad_x = 12, .pad_y = 6, .gap = 8,
                        .bg = CUI_COLOR_SURFACE, .align = CUI_ALIGN_CENTER) {
                    cui_icon(ui, CUI_ICON_TRIANGLE_ALERT, 14, CUI_COLOR_WARNING);
                    cui_text(ui, "Merge conflict detected in this file.", .font = CUI_FONT_MEDIUM,
                             .size = 12.5f, .color = CUI_COLOR_FOREGROUND);
                    cui_spacer(ui);
                    for (int side = 0; side < 2; ++side) {
                        bool ours = (side == 0);
                        if (cui_button(ui, ours ? "Use Ours" : "Use Theirs",
                                       .variant = CUI_BUTTON_SECONDARY,
                                       .size = CUI_SIZE_SM, .icon = CUI_ICON_CHECK)) {
                            if (mcode_remote_ws_is_set(&cur->remote)) {
                                (void)mcode_remote_git_action(app->remote, &cur->remote,
                                                              "resolve_conflict", c_rp,
                                                              NULL, NULL, ours, false, NULL, 0);
                            } else {
                                char err[256] = "";
                                if (mcode_git_resolve_conflict(c_wd, c_rp, ours, err, sizeof err)) {
                                    mcode_ui_refresh_workspace_git(app);
                                    app_chrome_notify(app->chrome, ui,
                                                      ours ? "Resolved conflict using ours."
                                                           : "Resolved conflict using theirs.",
                                                      CUI_TONE_SUCCESS);
                                    resolved_conflict = true;
                                } else if (err[0]) {
                                    app_chrome_notify(app->chrome, ui, err, CUI_TONE_DANGER);
                                }
                            }
                        }
                    }
                }
                cui_separator(ui);
                if (resolved_conflict) {
                    cur = (app->active_tab >= 0 && app->active_tab < app->tab_count &&
                           app->tabs[app->active_tab].kind == MCODE_TAB_DIFF)
                        ? &app->tabs[app->active_tab] : NULL;
                }
            }

            if (!cur) {
                mcode_ui_draw_chat(app, ui, thread);
            } else if (cur->remote_loading && !cur->diff_old && !cur->diff_new) {
                cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
                           .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                           .pad = 24, .gap = 10) {
                    cui_spinner(ui, 18.0f);
                    cui_muted(ui, "Loading remote diff...");
                }
            } else if (mcode_image_has_supported_ext(cur->rel_path)) {
                draw_visual_image_diff(app, ui, cur);
            } else {
                const char *old_t = cur->diff_old ? cur->diff_old : "";
                const char *new_t = cur->diff_new ? cur->diff_new : "";
                char old_hdr[560];
                char new_hdr[560];
                if (cur->staged) {
                    snprintf(old_hdr, sizeof old_hdr, "%s (HEAD)", cur->rel_path);
                    snprintf(new_hdr, sizeof new_hdr, "%s (Index)", cur->rel_path);
                } else {
                    snprintf(old_hdr, sizeof old_hdr, "%s (%s)", cur->rel_path,
                             cur->diff_untracked ? "Empty" : "Index");
                    snprintf(new_hdr, sizeof new_hdr, "%s (Working Tree)", cur->rel_path);
                }

                cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .pad = 8, .gap = 6) {
                    int prev_changes = cur->diff_change_count;
                    cui_push_id_int(ui, cur->id ? cur->id : 1);
                    cui_diff_result dr = cui_diff_view(
                        ui, "mcode-diff-view", old_t, new_t,
                        .mode = app->store.diff_inline_mode ? CUI_DIFF_INLINE : CUI_DIFF_SPLIT,
                        .language = mcode_lang_from_path(cur->rel_path),
                        .old_title = old_hdr,
                        .new_title = new_hdr,
                        .current = &cur->diff_change_idx,
                        .no_fold = true,
                        .ignore_eol = true,
                        .height = -1);
                    cui_pop_id(ui);
                    cur->diff_change_count = dr.changes;
                    if (dr.changes != prev_changes) {
                        cui_request_redraw(ui);
                    }
                }
            }
        } else if (cur->kind == MCODE_TAB_FILE) {
            bool cur_is_rem = mcode_remote_ws_is_set(&cur->remote);
            if (cur->remote_loading && !cur->text) {
                cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
                           .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                           .pad = 24, .gap = 10) {
                    cui_spinner(ui, 18.0f);
                    cui_muted(ui, "Loading remote file...");
                }
            } else if (cur->is_binary) {
                char full_img[MCODE_PATH_MAX] = "";
                const mcode_image_cache_entry *pimg = NULL;
                bool rem_loading = false;
                if (mcode_image_has_supported_ext(cur->rel_path)) {
                    if (cur_is_rem) {
                        if (mcode_ui_resolve_worker_image(app, &cur->remote, cur->rel_path, NULL,
                                                          full_img, sizeof full_img, &rem_loading)) {
                            pimg = mcode_ui_image_get(app, ui, full_img);
                        } else if (rem_loading) {
                            cui_request_wakeup(ui, 0.05f);
                        }
                    } else if (cur->workdir[0]) {
                        int n = snprintf(full_img, sizeof full_img, "%s/%s", cur->workdir, cur->rel_path);
                        if (n > 0 && (size_t)n < sizeof full_img) {
                            pimg = mcode_ui_image_get(app, ui, full_img);
                        }
                    }
                }
                if (rem_loading) {
                    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
                               .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                               .pad = 24, .gap = 10) {
                        cui_spinner(ui, 18.0f);
                        cui_muted(ui, "Loading remote image...");
                    }
                } else if (pimg && pimg->tex) {
                    if (strcmp(cur->img_path, full_img) != 0) {
                        snprintf(cur->img_path, sizeof cur->img_path, "%s", full_img);
                        memset(&cur->img_view, 0, sizeof cur->img_view);
                    }
                    char sz_buf[32], meta[128];
                    mcode_ui_format_file_size(cur->file_size, sz_buf, sizeof sz_buf);
                    snprintf(meta, sizeof meta, "%d × %d px · %s", pimg->width, pimg->height, sz_buf);
                    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .pad = 8, .gap = 6) {
                        cui_push_id_int(ui, cur->id ? cur->id : 1);
                        cui_id vid = cui_make_id(ui, "mcode-file-image-preview");
                        if (cui_get_rect(ui, vid).w <= 0.0f) cui_request_redraw(ui);
                        cui_image_viewer(ui, "mcode-file-image-preview",
                                         pimg->tex, pimg->width, pimg->height,
                                         &cur->img_view,
                                         .width = CUI_FILL, .height = CUI_FILL,
                                         .checkerboard = true);
                        cui_pop_id(ui);
                        cui_row(ui, .width = CUI_FILL, .pad_x = 4, .gap = 10, .align = CUI_ALIGN_CENTER) {
                            cui_text(ui, meta, .font = CUI_FONT_MONO, .size = 11.5f,
                                     .color = CUI_COLOR_TEXT_SECONDARY, .tabular = true, .nowrap = true);
                            cui_spacer(ui);
                            cui_text(ui, "Scroll to zoom · Drag to pan · Double-click for 100%",
                                     .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                        }
                    }
                } else {
                    char sz_buf[32], desc[128];
                    mcode_ui_format_file_size(cur->file_size, sz_buf, sizeof sz_buf);
                    snprintf(desc, sizeof desc, "Binary file (%s) — preview not available.", sz_buf);
                    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
                               .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                               .pad = 24, .gap = 10) {
                        cui_icon(ui, CUI_ICON_FILE, 28, CUI_COLOR_TEXT_MUTED);
                        cui_text(ui, cur->title, .font = CUI_FONT_MEDIUM, .size = 14.0f);
                        cui_muted(ui, desc);
                        if (!cur_is_rem && cur->workdir[0] &&
                            cui_button(ui, "Open Externally", .variant = CUI_BUTTON_SECONDARY,
                                       .size = CUI_SIZE_SM, .icon = CUI_ICON_EXTERNAL_LINK)) {
                            char full[MCODE_PATH_MAX + 512];
                            snprintf(full, sizeof full, "%s/%s", cur->workdir, cur->rel_path);
                            if (!open_external_url(full)) {
                                app_chrome_notify(app->chrome, ui, "Could not open file externally.",
                                                  CUI_TONE_WARNING);
                            }
                        }
                    }
                }
            } else {
                if (cur->disk_changed) {
                    bool do_reload = false;
                    bool do_overwrite = false;
                    bool do_close = false;
                    bool is_deleted = cur->disk_deleted;
                    cui_push_id(ui, "file-disk-conflict");
                    cui_row(ui, .id = "file-disk-conflict-banner", .width = CUI_FILL,
                            .pad_x = 12, .pad_y = 6, .gap = 8,
                            .bg = CUI_COLOR_SURFACE, .align = CUI_ALIGN_CENTER) {
                        cui_icon(ui, CUI_ICON_TRIANGLE_ALERT, 14, CUI_COLOR_WARNING);
                        cui_text(ui,
                                 is_deleted
                                     ? "This file was deleted on disk."
                                     : "File changed on disk by an agent or external tool.",
                                 .font = CUI_FONT_MEDIUM, .size = 12.5f,
                                 .color = CUI_COLOR_FOREGROUND, .width = CUI_FILL, .nowrap = true);
                        if (is_deleted) {
                            if (cui_button(ui, "Close Tab", .variant = CUI_BUTTON_SECONDARY,
                                           .size = CUI_SIZE_SM)) {
                                do_close = true;
                            }
                        } else {
                            if (cui_button(ui, "Reload from Disk", .variant = CUI_BUTTON_SECONDARY,
                                           .size = CUI_SIZE_SM, .icon = CUI_ICON_REFRESH_CW)) {
                                do_reload = true;
                            }
                        }
                        if (!cur->truncated &&
                            cui_button(ui, is_deleted ? "Save to Recreate" : "Overwrite",
                                       .variant = CUI_BUTTON_DANGER, .size = CUI_SIZE_SM,
                                       .icon = CUI_ICON_SAVE)) {
                            do_overwrite = true;
                        }
                    }
                    cui_pop_id(ui);
                    cui_separator(ui);
                    if (do_close) {
                        mcode_ui_close_inspector_tab(app, app->active_tab);
                    } else if (do_reload) {
                        mcode_ui_reload_inspector_tab(app, ui, app->active_tab);
                    } else if (do_overwrite) {
                        mcode_ui_save_inspector_tab_ex(app, ui, app->active_tab, true);
                    }
                    cur = (app->active_tab >= 0 && app->active_tab < app->tab_count &&
                           app->tabs[app->active_tab].kind == MCODE_TAB_FILE)
                        ? &app->tabs[app->active_tab] : NULL;
                }
                if (cur && !cur->is_binary) {
                    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .pad = 8, .gap = 6) {
                        if (cur->truncated) {
                            char sz_buf[32], msg[192];
                            mcode_ui_format_file_size(cur->file_size, sz_buf, sizeof sz_buf);
                            bool can_load_full = !cur_is_rem && (cur->file_size <= (int64_t)MCODE_FS_FULL_MAX_BYTES);
                            if (cur_is_rem) {
                                snprintf(msg, sizeof msg,
                                         "Showing remote preview of %s (read-only; exceeds 1.5 MB remote limit).",
                                         sz_buf);
                            } else if (can_load_full) {
                                snprintf(msg, sizeof msg, "Showing first 4 MB of %s (read-only).", sz_buf);
                            } else {
                                snprintf(msg, sizeof msg,
                                         "Showing first 4 MB of %s (read-only; exceeds 64 MB editor limit).",
                                         sz_buf);
                            }
                            bool do_load_full = false;
                            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                                cui_box(ui, .width = CUI_FILL) {
                                    cui_alert(ui, msg, .tone = CUI_TONE_INFO);
                                }
                                if (can_load_full &&
                                    cui_button(ui, "Load Full File",
                                               .variant = CUI_BUTTON_SECONDARY,
                                               .size = CUI_SIZE_SM)) {
                                    do_load_full = true;
                                }
                            }
                            if (do_load_full) {
                                mcode_ui_load_full_inspector_tab(app, ui, app->active_tab);
                            }
                        }
                        cui_code_editor_result er = draw_code_editor_pane(
                            app, ui, cur, "mcode-file-editor",
                            mcode_lang_from_path(cur->rel_path), cur->truncated, 12.5f);
                        if (er.focused) editor_focused = true;
                        if (er.changed && !cur->truncated) cur->dirty = true;
                        if (!cur->truncated && cur->text &&
                            ((size_t)er.length + 16384 >= cur->buf_cap || er.refused) &&
                            cur->buf_cap < (size_t)MCODE_FS_FULL_MAX_BYTES + 65536) {
                            size_t ncap = cur->buf_cap * 2;
                            size_t max_cap = (size_t)MCODE_FS_FULL_MAX_BYTES + 65536;
                            if (ncap > max_cap) ncap = max_cap;
                            if (ncap > cur->buf_cap) {
                                char *grown = realloc(cur->text, ncap);
                                if (grown) { cur->text = grown; cur->buf_cap = ncap; }
                            }
                        }
                    }
                } else if (!cur) {
                    mcode_ui_draw_chat(app, ui, thread);
                }
            }
        } else if (cur->kind == MCODE_TAB_COMMIT) {
            if (cur->remote_loading && !cur->text) {
                cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
                           .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                           .pad = 24, .gap = 10) {
                    cui_spinner(ui, 18.0f);
                    cui_muted(ui, "Loading remote commit diff...");
                }
            } else {
                cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .pad = 8, .gap = 6) {
                    cui_code_editor_result er = draw_code_editor_pane(
                        app, ui, cur, "mcode-commit-diff", "diff", true, 12.0f);
                    if (er.focused) editor_focused = true;
                }
            }
        }

        /* Primary+L sends the active inspector selection/file/commit to Chat */
        cur = (app->active_tab >= 0 && app->active_tab < app->tab_count)
            ? &app->tabs[app->active_tab] : NULL;
        if (cur && !mcode_ui_any_modal_open(app) &&
            !term_focused && (editor_focused || !cui_wants_keyboard(ui)) &&
            cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_L)) {
            cui_key_consume(ui, CUI_KEY_L);
            cui_input_text_consume(ui);
            send_inspector_tab_to_chat(app, ui, cur);
        }
    }
}
