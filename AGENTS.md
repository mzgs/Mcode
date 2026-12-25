# Working on this app

This is a C99 desktop app using [Better-C-UI](https://github.com/mzgs/Better-C-UI).
Keep changes small and use existing CUI components before adding custom drawing
or dependencies.

## Layout

- `main.c`: user-facing entry point (`app_state`, `app_chrome_register_actions()`, `frame()`, `main()`).
- `resources/`: app icons (`app.png`, `app.icns`, `app.ico`, `generate_icons.sh`) and OS metadata templates (`Info.plist.in`, `app.rc.in`, `app.desktop.in`).
- `src/chrome/`: app chrome (`app_chrome.{h,c}`, `app_theme.{h,c}`, `settings_dialog.c`, `command_palette.c`, `updater.{h,c}`).
- `src/mcode/`: core control plane and UI panels:
  - `mcode_types.{h,c}`: data models (projects, threads, turns, blocks, diffs, quotas).
  - `mcode_thread.h`: portable C99 threading primitives (Win32 + POSIX).
  - `mcode_proc.{h,c}`: cross-platform async subprocesses (POSIX + Win32) with env overrides and process-tree kill.
  - `mcode_agent.{h,c}`: Claude Code, Codex, and Antigravity CLI streaming adapters, usage trackers, model catalog, title & commit-msg generators.
  - `mcode_git.{h,c}`: Git status/diff/stage/commit/push/sync/PR, branches, worktrees, stash, log, checkpoints, and binary ref extraction.
  - `mcode_files.{h,c}`: lazy file explorer tree, file CRUD, atomic saves, project file listing, and text search.
  - `mcode_store.{h,c}`: SQLite persistence (`mcode.db`, WAL mode, FTS5 full-text search, paginated/lazy thread loading, SQL usage aggregation), thread fork/rewind/Markdown export.
  - `mcode_cli_updates.{h,c}`: async CLI version checking and updates.
  - `mcode_ui*.{h,c}`: main layout, sidebar, chat & composer, multi-tab editable inspector & diffs, multi-tab terminal, image cache, usage/updates popovers, and dialogs.
- `src/log/`: thread-safe, size-capped file logging and crash signal handlers (`app_log.{h,c}`).
- `src/settings/`: JSON persistence, atomic writes, and keybinding helpers (`settings.{h,c}`).
- `src/platform/`: OS-specific dark mode, window positioning, clipboard images, OS notifications, image decoding, and macOS native menu bar (`platform.h`, `platform_*.{c,m}`, `app_menu.h`, `app_menu_macos.m`).
- `tests/`: unit and interactive UI tests (`mcode_tests.c`, `ui_tests.c`, `settings_tests.c`, `updater_tests.c`, `log_tests.c`).

## Library reference

- `CMakeLists.txt` pins the library revision through FetchContent. Preserve the
  pin unless updating the library is part of the task.
- Configure the project first to populate `build/_deps/cui-src/`.
- Before using an unfamiliar API, read the pinned checkout's
  `docs/getting-started.md`, relevant `docs/components.md` or
  `docs/components-more.md` entries, and public headers in `include/cui/`.
  Use `examples/` for complete usage patterns. Check actual signatures rather
  than guessing APIs from other UI libraries or newer online documentation.
- Keep app changes in this repository's source files. Files under `build/`,
  including the fetched library, are generated or disposable.

## CUI conventions

- Keep `int main(int argc, char **argv)` and the `cui_app_run` callback setup in `main.c`.
  CUI owns window creation, the event loop, rendering, and cleanup.
- Describe the UI inside `frame()` every frame. Store persistent application
  state outside its automatic local variables, using static state or the
  callback's `user` pointer as needed.
- Include `<cui/cui_app.h>` for the app layer and `<cui/cui.h>` for widgets.
  Use C99 designated options, for example
  `cui_button(ui, "Save", .variant = CUI_BUTTON_PRIMARY)`.
- Handle widget return values for interactions. Give repeated widgets stable,
  unique IDs with `##suffix` labels or balanced `cui_push_id_*`/`cui_pop_id` calls.
- Do not `return`, `break`, or `goto` out of CUI container macro blocks; their
  end calls must run. Use explicit begin/end APIs when early exits are needed.
- Keep the frame callback responsive. The app sleeps when idle; leave
  continuous rendering off unless the feature needs it.
- Retain `cui::cui` linking and `cui_app_target(mcode)` in CMake so platform
  libraries and GUI executable flags remain correct.

## Build and verify

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

CTest runs `mcode_tests`, `ui_tests`, `settings_tests`, `updater_tests`, `log_tests`, `window_smoke`, and (on macOS) `run_script_smoke`. The smoke tests need a graphical desktop, save
`build/window-smoke.png`, and check startup, rendering, and exit.

### Windows line endings

Git may check out Windows fixtures with CRLF (`\r\n`). For text comparisons
where newline style is irrelevant, accept both LF and CRLF or normalize before
comparing. Keep byte-exact checks strict and control fixture line endings with
`.gitattributes`. Use `seed.txt text eol=crlf` in a test fixture to exercise CRLF
checkouts on any runner.

### Cross-platform & `ui_tests.c` rules (prevent CI regressions)

Local macOS runs miss Linux/Windows-only behavior. Follow these rules whenever
adding or editing UI code or `tests/ui_tests.c`:

- **Never click hardcoded window coordinates (especially `y < 40`)**: On Linux
  and Windows (`#ifndef __APPLE__`), `app_chrome_begin_frame()` renders an
  in-window menu bar (`File | Edit | View | Help`) at `y = 0..32`. Hardcoded
  clicks like `(12, 12)` open the `File` dropdown over the sidebar and break
  subsequent scroll/hit-test checks. Always derive click targets from
  `cui_get_rect()` of the actual widget or scrim (e.g. `qo-scrim`).
- **Keep every `ui_tests.c` section isolated**: `ui_tests.c` runs all scenarios
  in one shared `mcode_app` session. Clean up everything a test creates or
  mutates: remove **both** temporary threads and temporary projects (removing a
  project alone leaves orphaned threads), close modals/popovers/menus/context
  menus, clear `thread_search` and queued notices, and restore theme/layout
  settings. When selecting an existing thread/project, verify its project still
  exists (`mcode_store_find_project() != NULL`).
- **Never let cross-platform tests depend on `#ifndef _WIN32` side effects**:
  If a POSIX-only block creates server turns, files, or state, later shared
  tests must not assume that state exists on Windows—either make the block
  self-contained, provide a `.cmd` Windows equivalent, or query the exact
  precondition (e.g. `tt->stored_turn_count > 0`) instead of a hardcoded title.
- **Respect Windows limits & MSVC rules**:
  - Keep fixture paths short: CI temp dirs on Windows are ~70 chars and atomic
    saves add `.<pid>.<seq>.tmp` (~20 chars), so keep relative test paths well
    under ~150 chars to stay below Windows `MAX_PATH` (260).
  - Normalize `/` vs `\` in path comparisons and keep large structs/buffers
    (`> 32 KB`) off the stack (Windows default stack is 1 MB; use `static` or
    heap).
  - Never use raw `echo %%*` in Windows `.cmd` test mocks when assertions match
    multi-token argument strings (`win32_append_cmd_arg` quotes every `.cmd`
    argument, so `%*` logs `"-flag" "val"` instead of `-flag val`). Log
    unquoted `%%~1 .. %%~9` (or build unquoted args in a `shift` loop with
    delayed expansion when > 9 args).
  - Never place `#ifdef`/`#else` inside macro arguments (MSVC `error C2121`).
- **Handle CUI rect caching & scroll clamping accurately**:
  - `cui_get_rect(ui, id)` returns the cached `states[]` rect (retained for up
    to 300 frames even after a widget stops rendering), so `r.w == 0` does not
    prove a widget disappeared—assert layout shifts of visible neighbors or
    non-effect of clicks instead.
  - `cui_scroll_to(ui, id, y)` clamps against the *previous* frame's
    `content_h`. After expanding/unfiltering content that grows a scroll view,
    step 1 frame first, call `cui_scroll_to()`, then step ~4 frames so the
    scroll tween settles before reading widget rects.
- **Poll async work; make terminal tests wrap-safe & patient on Windows**:
  - Never rely on a fixed small `step_frames(N)` for subprocesses, git ops,
    or relay/worker RPCs—poll in a bounded loop with short sleeps.
  - Use `git --no-optional-locks` for read-only status/diff commands so
    background refreshes do not race with commits on `.git/index.lock`.
  - On Windows ConPTY/PowerShell, startup and Ctrl+C cancellation are slow and
    narrow panes wrap long lines: use short unique wrap-safe markers and wait
    for readiness/cancellation to settle before sending the next command.

### Mandatory verification for new features & UI changes

Never treat a feature as complete based on compilation or backend unit tests alone:

- Audit Better-C-UI's widget internals in `build/_deps/cui-src/src/` alongside every newly added or changed UI feature (focus handling, key consumption, Tab/Escape routing, modal lifecycle, scroll and layout behavior).
- Check and fix all interactive, layout, shortcut, and memory-safety issues (such as use-after-free when actions mutate or reallocate arrays/tabs/threads mid-frame).
- Add or extend automated multi-frame UI interaction tests in `tests/ui_tests.c` driving real `cui_ctx` + `app_chrome` + `mcode_app` frames with synthetic keyboard, text, and mouse input.
- Render screenshots with `./build/ui_tests --screenshots build/ui-screenshots` and visually inspect the rendered PNGs across both dark and light themes for clipping, overlap, contrast, and alignment.
- Also run the app when needed to exercise live interactions, keyboard navigation, resizing, and light/dark themes. On macOS launch with `./run.sh` to build changed files and run; see `README.md` for other platforms.
- Report all checks performed and any platform or interaction left untested.
