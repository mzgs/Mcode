<div align="center">

<img src="resources/app.png" alt="Mcode icon" width="92" height="92">

# Mcode

**One fast, native desktop workspace for Claude Code, OpenAI Codex, and Antigravity CLI.**

Run multiple AI coding agents side by side across all your repositories — with live approvals, visual diffs, built-in Git tools, an editable code viewer, and a multi-tab terminal.

<p>
  <a href="https://github.com/mzgs/Mcode/releases/latest">Download Latest Release</a>
  &nbsp;·&nbsp;
  <a href="#install">Install</a>
  &nbsp;·&nbsp;
  <a href="#features">Features</a>
  &nbsp;·&nbsp;
  <a href="#keyboard-shortcuts">Shortcuts</a>
</p>

<p>
  <strong>macOS · Windows · Linux</strong> &nbsp;·&nbsp; <a href="LICENSE">MIT License</a>
</p>

</div>

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/screenshots/workspace-hero.png">
    <source media="(prefers-color-scheme: light)" srcset="docs/screenshots/light-workspace.png">
    <img src="docs/screenshots/workspace-hero.png" alt="Mcode workspace with multi-agent sidebar, streaming chat transcript, implementation checklist, live Git changes, and provider quota bar" width="100%">
  </picture>
</p>

---

## Install

### macOS & Linux

Install or update the latest release in one command:

```sh
curl -fsSL https://raw.githubusercontent.com/mzgs/Mcode/main/install.sh | sh
```

- **macOS**: installs `Mcode.app` into `/Applications` (or `~/Applications`).
- **Linux**: installs `mcode` into `~/.local/bin` along with a desktop entry and app icon.

### Windows & Manual Downloads

Download the latest archive for **macOS**, **Windows**, or **Linux** directly from the [GitHub Releases](https://github.com/mzgs/Mcode/releases/latest) page.

### Supported AI Coding CLIs

Mcode works with the AI coding agents you already have installed and signed into:

- **Claude Code** (`claude`)
- **OpenAI Codex** (`codex`)
- **Antigravity CLI** (`agy`)

Install at least one CLI and launch Mcode — it automatically detects available agents, or you can point to custom paths anytime in **Settings**.

### Remote Machines (Self-Hosted Relay)

Control AI coding agents on another computer across different networks (for example, run Codex on your Windows PC and manage it from your Mac) without VPN setup.

**1. Install the relay server on any Linux VPS (one command):**

```sh
curl -fsSL https://raw.githubusercontent.com/mzgs/Mcode/main/install-relay.sh | sudo sh
```

This installs the headless `mcode-relay` service (`systemd`, port `7420`), generates a 256-bit auth key (`/etc/mcode-relay/relay.key`), and prints your Relay Address and Auth Key. All traffic is authenticated and ChaCha20-Poly1305 encrypted using that key.

**2. Auto-install Mcode & register the background worker on the machine you want to control:**

- **Windows (PowerShell — no admin required, auto-starts at logon via Scheduled Task):**
  ```powershell
  & ([scriptblock]::Create((irm https://raw.githubusercontent.com/mzgs/Mcode/main/install-worker.ps1))) -Relay <vps-ip>:7420 -Key <auth-key> -Name win-pc
  ```
- **macOS & Linux (auto-starts via LaunchAgent / systemd user service):**
  ```sh
  curl -fsSL https://raw.githubusercontent.com/mzgs/Mcode/main/install-worker.sh | sh -s -- --relay <vps-ip>:7420 --key <auth-key> --name dev-box
  ```

Both installers automatically download Mcode, store the auth key in a private user-only file (`~/.mcode/worker.key`), start the headless worker immediately, and re-start it automatically on reboot/logon. Once running, the worker checks GitHub Releases every day and automatically updates and restarts itself when idle (pass `--no-auto-update` to disable). Pass `-Uninstall` (Windows) or `--uninstall` (macOS/Linux) anytime to remove the background service.

**3. Connect from Mcode on your Mac / laptop:**

Open **Settings → Remote**, enable **Connect to remote relay**, and paste the **Relay server** and **Auth key**. Your remote machine appears in the sidebar so you can add remote folders, start/steer/stop Codex/Claude/Antigravity sessions, and respond to approvals and questions — even if your laptop sleeps and reconnects later.

---

## Features

### Run Multiple Agents in Parallel

Keep Claude Code, Codex, and Antigravity CLI working simultaneously across multiple projects without losing track of what needs your attention.

<p align="center">
  <img src="docs/screenshots/parallel-agents.png" alt="Parallel agents running across isolated branches with interactive multi-choice questions and live waiting indicators" width="100%">
</p>

- **Isolated Git worktrees per thread** so parallel agents never overwrite each other's changes.
- **Multi-Provider Test** in the project menu or Command Palette sends one task to multiple provider, model, and reasoning-effort combinations. Switch between runs in one thread. Each run has its own chat and worktree under `<project>/.mcode-worktrees/`. Runs start from the current Git commit or a private snapshot for folders without a commit.
- **Interactive approvals & questions** right inside the chat — review shell commands, pick from multi-choice options, or type custom guidance.
- **Live steering & message queuing** to redirect a running agent mid-task or line up follow-up prompts.
- **Instant attention switching**: jump straight to the next agent waiting for input (`Cmd/Ctrl+Shift+J`) and get optional desktop notifications with sound when tasks finish.

---

### Review Diffs, Edit Code & Ship with Git

Inspect every change an agent makes, edit files directly, and commit or open pull requests without leaving Mcode.

<p align="center">
  <img src="docs/screenshots/code-diff-review.png" alt="Side-by-side syntax-highlighted code diff with multi-tab editor and Git changes panel in Tokyo Night theme" width="100%">
</p>

- **Split & inline code diffs** with syntax highlighting, plus side-by-side **Before / After visual image diffs**.
- **Multi-tab file viewer & editor** alongside chat (`Cmd/Ctrl+S` to save, `Cmd/Ctrl+W` to close), with a live project file explorer supporting create, rename, move, and delete. Drag files or folders onto a folder to move them, or onto the project header to move them to the root. Press Escape to cancel.
- **Full Git workflow**: per-file staging & discarding, one-click AI-written commit messages, branch switching, stashes, commit history, merge conflict resolution (`Use Ours` / `Use Theirs`), push/pull/sync, and pull request creation.
- **Seamless external editor handoff**: open any project, file, or chat line link in **VS Code**, **Cursor**, **Zed**, **Neovim**, or a custom editor (`Cmd/Ctrl+Shift+E`), or send selected code right back to chat (`Cmd/Ctrl+L`).

---

### Built-in Terminal & Everyday Flow

Everything you need around the conversation is one keystroke away.

<p align="center">
  <img src="docs/screenshots/terminal-workspace.png" alt="Integrated multi-tab terminal showing test results alongside project quick actions in Catppuccin Mocha theme" width="100%">
</p>

- **Multi-tab integrated terminal** with scrollback search (`Cmd/Ctrl+F`) and reusable per-project **Quick Actions** (like `Test`, `Build`, or `Dev`).
- **Rich composer**: paste screenshots from your clipboard (`Cmd/Ctrl+V`), drag and drop files or images, type `@` to mention files, and use `/` for live provider-native slash commands.
- **Safe experimentation**: fork any thread to try another direction, rewind a turn to restore files from automatic checkpoints, or export a conversation to Markdown.
- **Fast navigation & visibility**: fuzzy **Quick Open** (`Cmd/Ctrl+P`), **Search & Replace** across your project (`Cmd/Ctrl+Shift+G`), full-text thread filtering, live **usage & rate-limit tracking** in the status bar, and automatic CLI update checks.

---

### 12 Built-in Themes & Full Customization

Make Mcode feel at home in both light and dark setups.

<p align="center">
  <img src="docs/screenshots/themes-appearance.png" alt="Appearance settings showing all 12 built-in light and dark themes, accent color picker, and text scale slider" width="100%">
</p>

- **12 handcrafted themes**: *System*, *Dark Default*, *Light*, *Tokyo Night*, *Catppuccin Mocha*, *Catppuccin Latte*, *Dracula*, *Nord*, *Gruvbox Dark*, *One Dark*, *Solarized Dark*, and *Solarized Light*.
- **Personalize your workspace**: choose accent colors, adjust text scale, toggle status bar providers, and rebind any keyboard shortcut in **Settings → Keybindings**.
- **Project-level defaults**: configure global or per-project custom instructions, environment variables, and MCP config paths.

---

## Keyboard Shortcuts

| Action | macOS | Windows / Linux |
| --- | --- | --- |
| Command Palette | `Cmd+K` | `Ctrl+K` |
| Quick Open File | `Cmd+P` | `Ctrl+P` |
| New Thread | `Cmd+N` | `Ctrl+N` |
| Jump to Next Waiting Agent | `Cmd+Shift+J` | `Ctrl+Shift+J` |
| Open in External Editor | `Cmd+Shift+E` | `Ctrl+Shift+E` |
| Send File / Selection to Chat | `Cmd+L` | `Ctrl+L` |
| Search in Project | `Cmd+Shift+G` | `Ctrl+Shift+G` |
| Find in Chat / Terminal | `Cmd+F` | `Ctrl+F` |
| Add or Create Project | `Cmd+Shift+O` | `Ctrl+Shift+O` |
| Git Branches, Stash & History | `Cmd+Shift+B` | `Ctrl+Shift+B` |
| Commit Changes | `Cmd+Shift+C` | `Ctrl+Shift+C` |
| Push & Create PR | `Cmd+Shift+P` | `Ctrl+Shift+P` |
| Toggle Sidebar / Changes / Terminal | `Cmd+B` / `Cmd+D` / `Cmd+J` | `Ctrl+B` / `Ctrl+D` / `Ctrl+J` |
| Save / Close Active Tab | `Cmd+S` / `Cmd+W` | `Ctrl+S` / `Ctrl+W` |
| Settings | `Cmd+,` | `Ctrl+,` |

Every shortcut can be customized in **Settings → Keybindings**.

---

<details>
<summary><strong>Build from Source</strong></summary>

Requires a C99 compiler (Clang, GCC, or MSVC), CMake 3.14+, and Git (plus `libx11-dev` on Linux).

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
```

- **macOS**: `./run.sh` (or `open build/Mcode.app`)
- **Linux**: `./build/mcode`
- **Windows**: `build\Release\mcode.exe`

</details>

## License

MIT — see [LICENSE](LICENSE).
