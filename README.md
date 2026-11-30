# Mcode

A fast, native C99 desktop control plane for AI coding agents — built on [Better-C-UI](https://github.com/mzgs/Better-C-UI).

Mcode orchestrates **Claude Code**, **OpenAI Codex**, and **Antigravity CLI** side-by-side across multiple repositories with live streaming transcripts, tool approval/question controls, Git worktrees & source control, an editable multi-tab file/diff inspector, and a multi-tab integrated terminal.

## Features

- **Multi-Agent Orchestration**: First-class streaming adapters for Claude Code (`stream-json` control protocol), Codex (`app-server` JSON-RPC), and Antigravity CLI (`acp` stdio JSON-RPC), including live steering, message queuing, permission modes, interactive tool approvals, and user questions.
- **Git & Parallel Workspaces**:
  - Isolated **Git worktrees** per thread so parallel agents never step on each other's working tree.
  - Branch switcher/creator/deleter, stash management (push/pop/apply/drop), commit history & diff viewer, per-file staging/discarding, merge conflict detection & one-click `Ours`/`Theirs` resolution.
  - AI-generated commit messages, async push/pull/sync/fetch, PR creation (`gh` CLI or browser compare URL), and side-by-side **visual Before/After image diffs**.
- **Multi-Tab Editable Inspector & Search**:
  - Open multiple file, diff, and commit tabs alongside Chat (`Cmd/Ctrl+S` save, `Cmd/Ctrl+W` close), or hand off any project, file, or chat line link to a configurable external editor (**VS Code**, **Cursor**, **Zed**, **Neovim**, or custom command) with `Cmd/Ctrl+Shift+E`.
  - Project file explorer with New File, New Folder, Rename, Delete, and `.gitignore`-aware status badges.
  - Fuzzy **Quick Open** (`Cmd/Ctrl+P`), **Project-wide Text Search** (`Cmd/Ctrl+Shift+G`), **Find in Chat** (`Cmd/Ctrl+F`), and full-text sidebar thread search.
- **Chat & Terminal Ergonomics**:
  - Clipboard image paste (`Cmd/Ctrl+V`), drag-and-drop file/image attachments, `@` file mention autocomplete, and live provider-native `/` slash command autocomplete retrieved directly from Claude Code, Antigravity CLI, and Codex.
  - Thread forking, turn editing/rewinding with automatic non-destructive Git tree checkpoints, and Markdown transcript export.
  - Multi-tab integrated terminal (`cui::vterm`) with project quick actions and scrollback search.
  - Global & per-project custom instructions, environment variables, MCP config paths, provider usage & rate-limit tracking, CLI auto-update checks, and background OS notifications with optional alert sounds.
- **Native & Lightweight**: Pure C99 desktop app for macOS, Windows, and Linux with SQLite (WAL + FTS5) paginated/lazy workspace & thread persistence, JSON settings, LRU texture caching with automatic disk cache eviction, and 12 built-in themes.

## Requirements

- C99 compiler (Clang, GCC, or MSVC) and CMake 3.14+
- Git (for repository features and FetchContent dependencies)
- **Linux**: `libx11-dev` (and `libgdk-pixbuf-2.0-0` for image decoding; optional `xclip` or `wl-paste` for clipboard images, `libnotify-bin` for desktop notifications)
- At least one supported AI coding CLI installed (`claude`, `codex`, or `agy`) — paths can also be customized in Settings.

## Build & Run

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
```

Run Mcode:
- **macOS**: `./run.sh` (or `open build/Mcode.app`)
- **Linux**: `./build/mcode`
- **Windows**: `build\Release\mcode.exe`

## Tests

```sh
ctest --test-dir build -C Release --output-on-failure
```

CTest runs unit tests (`mcode_tests`, `settings_tests`, `updater_tests`, `log_tests`) plus graphical smoke tests (`window_smoke`, and `run_script_smoke` on macOS). On headless Linux, run under `xvfb-run -a` with `CUI_RENDERER=software`.

## Key Shortcuts

| Action | macOS | Windows / Linux |
| --- | --- | --- |
| Command Palette | `Cmd+K` | `Ctrl+K` |
| Quick Open File | `Cmd+P` | `Ctrl+P` |
| Open in External Editor | `Cmd+Shift+E` | `Ctrl+Shift+E` |
| Search in Project | `Cmd+Shift+G` | `Ctrl+Shift+G` |
| Find in Chat / Terminal | `Cmd+F` | `Ctrl+F` |
| New Thread | `Cmd+N` | `Ctrl+N` |
| Jump to Next Waiting Agent | `Cmd+Shift+J` | `Ctrl+Shift+J` |
| Add / Create / Clone Project | `Cmd+Shift+O` | `Ctrl+Shift+O` |
| Create New Project | `Cmd+Shift+N` | `Ctrl+Shift+N` |
| Git Branches, Stash & History | `Cmd+Shift+B` | `Ctrl+Shift+B` |
| Commit Changes | `Cmd+Shift+C` | `Ctrl+Shift+C` |
| Push & Create PR | `Cmd+Shift+P` | `Ctrl+Shift+P` |
| Toggle Sidebar / Changes / Terminal | `Cmd+B` / `Cmd+D` / `Cmd+J` | `Ctrl+B` / `Ctrl+D` / `Ctrl+J` |
| Save / Close Active File Tab | `Cmd+S` / `Cmd+W` | `Ctrl+S` / `Ctrl+W` |
| Settings | `Cmd+,` | `Ctrl+,` |

All keybindings can be customized in **Settings → Keybindings**.

## License

MIT — see [LICENSE](LICENSE).
