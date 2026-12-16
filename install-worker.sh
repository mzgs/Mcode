#!/bin/sh
set -eu

# Install Mcode and register an auto-starting headless remote worker on macOS or Linux.
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/mzgs/Mcode/main/install-worker.sh | sh -s -- --relay 92.6.163.21:7420 --key mcr_... --name dev-box
#   curl -fsSL https://raw.githubusercontent.com/mzgs/Mcode/main/install-worker.sh | sh -s -- --uninstall
#
# Environment overrides:
#   MCODE_RELAY_URL   Relay address (host:port)
#   MCODE_RELAY_KEY   Relay auth key
#   MCODE_WORKER_NAME Display name for this machine (default: hostname)
#   REPO              GitHub "owner/repo" (default: mzgs/Mcode)
#   VERSION           Optional release tag to install

REPO="${REPO:-mzgs/Mcode}"
VERSION="${VERSION:-}"
RELAY="${MCODE_RELAY_URL:-}"
KEY="${MCODE_RELAY_KEY:-}"
NAME="${MCODE_WORKER_NAME:-}"
SKIP_INSTALL=0
UNINSTALL=0

while [ $# -gt 0 ]; do
    case "$1" in
        --relay)        RELAY="${2:-}"; shift 2 ;;
        --relay=*)      RELAY="${1#*=}"; shift ;;
        --key)          KEY="${2:-}"; shift 2 ;;
        --key=*)        KEY="${1#*=}"; shift ;;
        --name)         NAME="${2:-}"; shift 2 ;;
        --name=*)       NAME="${1#*=}"; shift ;;
        --version)      VERSION="${2:-}"; shift 2 ;;
        --version=*)    VERSION="${1#*=}"; shift ;;
        --repo)         REPO="${2:-}"; shift 2 ;;
        --repo=*)       REPO="${1#*=}"; shift ;;
        --skip-install) SKIP_INSTALL=1; shift ;;
        --uninstall)    UNINSTALL=1; shift ;;
        *)
            echo "Unknown option: $1" >&2
            exit 2
            ;;
    esac
done

OS_RAW="$(uname -s)"
MCODE_DIR="$HOME/.mcode"
KEY_FILE="$MCODE_DIR/worker.key"
LOG_FILE="$MCODE_DIR/worker.log"
PLIST_LABEL="com.mzgs.mcode.worker"
PLIST_PATH="$HOME/Library/LaunchAgents/${PLIST_LABEL}.plist"
SYSTEMD_DIR="$HOME/.config/systemd/user"
SYSTEMD_UNIT="$SYSTEMD_DIR/mcode-worker.service"

if [ "$UNINSTALL" = "1" ]; then
    echo "Stopping and removing Mcode Worker..."
    if [ "$OS_RAW" = "Darwin" ]; then
        launchctl bootout "gui/$(id -u)/$PLIST_LABEL" 2>/dev/null || \
        launchctl unload "$PLIST_PATH" 2>/dev/null || true
        rm -f "$PLIST_PATH"
    elif [ "$OS_RAW" = "Linux" ]; then
        if command -v systemctl >/dev/null 2>&1; then
            systemctl --user disable --now mcode-worker.service 2>/dev/null || true
            rm -f "$SYSTEMD_UNIT"
            systemctl --user daemon-reload 2>/dev/null || true
        fi
    fi
    rm -f "$KEY_FILE" "$MCODE_DIR/worker-last-update-check"
    echo "Mcode Worker uninstalled."
    exit 0
fi

if [ -z "$RELAY" ]; then
    echo "Error: --relay <host:port> is required." >&2
    exit 2
fi
if [ -z "$KEY" ]; then
    echo "Error: --key <auth-key> is required." >&2
    exit 2
fi
if [ -z "$NAME" ]; then
    NAME="$(hostname -s 2>/dev/null || hostname 2>/dev/null || echo mcode-worker)"
fi

if ! command -v curl >/dev/null 2>&1; then
    echo "curl is required." >&2
    exit 1
fi

if [ "$SKIP_INSTALL" != "1" ]; then
    echo "Installing / updating Mcode..."
    if [ -n "$VERSION" ]; then
        REPO="$REPO" curl -fsSL --proto =https --proto-redir =https --tlsv1.2 \
            "https://raw.githubusercontent.com/$REPO/main/install.sh" | REPO="$REPO" sh -s -- "$VERSION"
    else
        REPO="$REPO" curl -fsSL --proto =https --proto-redir =https --tlsv1.2 \
            "https://raw.githubusercontent.com/$REPO/main/install.sh" | REPO="$REPO" sh
    fi
fi

MCODE_BIN=""
if [ "$OS_RAW" = "Darwin" ]; then
    if [ -x "/Applications/Mcode.app/Contents/MacOS/Mcode" ]; then
        MCODE_BIN="/Applications/Mcode.app/Contents/MacOS/Mcode"
    elif [ -x "$HOME/Applications/Mcode.app/Contents/MacOS/Mcode" ]; then
        MCODE_BIN="$HOME/Applications/Mcode.app/Contents/MacOS/Mcode"
    elif command -v mcode >/dev/null 2>&1; then
        MCODE_BIN="$(command -v mcode)"
    fi
else
    if [ -x "$HOME/.local/bin/mcode" ]; then
        MCODE_BIN="$HOME/.local/bin/mcode"
    elif command -v mcode >/dev/null 2>&1; then
        MCODE_BIN="$(command -v mcode)"
    fi
fi

if [ -z "$MCODE_BIN" ]; then
    echo "Could not locate installed Mcode binary." >&2
    exit 1
fi

mkdir -p "$MCODE_DIR"
chmod 700 "$MCODE_DIR"
umask 077
printf '%s\n' "$KEY" > "$KEY_FILE.tmp"
mv "$KEY_FILE.tmp" "$KEY_FILE"
chmod 600 "$KEY_FILE"

xml_escape() {
    printf '%s' "$1" | sed -e 's/&/\&amp;/g' -e 's/</\&lt;/g' -e 's/>/\&gt;/g'
}

SERVICE_NOTE=""
if [ "$OS_RAW" = "Darwin" ]; then
    mkdir -p "$HOME/Library/LaunchAgents"
    BIN_XML="$(xml_escape "$MCODE_BIN")"
    RELAY_XML="$(xml_escape "$RELAY")"
    KEYF_XML="$(xml_escape "$KEY_FILE")"
    NAME_XML="$(xml_escape "$NAME")"
    LOG_XML="$(xml_escape "$LOG_FILE")"
    PATH_XML="$(xml_escape "/opt/homebrew/bin:/usr/local/bin:$HOME/.local/bin:/usr/bin:/bin:/usr/sbin:/sbin")"

    cat > "$PLIST_PATH" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>$PLIST_LABEL</string>
    <key>ProgramArguments</key>
    <array>
        <string>$BIN_XML</string>
        <string>--serve</string>
        <string>--relay</string>
        <string>$RELAY_XML</string>
        <string>--key-file</string>
        <string>$KEYF_XML</string>
        <string>--name</string>
        <string>$NAME_XML</string>
    </array>
    <key>EnvironmentVariables</key>
    <dict>
        <key>PATH</key>
        <string>$PATH_XML</string>
    </dict>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <true/>
    <key>StandardOutPath</key>
    <string>$LOG_XML</string>
    <key>StandardErrorPath</key>
    <string>$LOG_XML</string>
</dict>
</plist>
EOF

    launchctl bootout "gui/$(id -u)/$PLIST_LABEL" 2>/dev/null || \
    launchctl unload "$PLIST_PATH" 2>/dev/null || true
    launchctl bootstrap "gui/$(id -u)" "$PLIST_PATH" 2>/dev/null || \
    launchctl load -w "$PLIST_PATH"
    SERVICE_NOTE="macOS LaunchAgent ($PLIST_PATH)"

elif [ "$OS_RAW" = "Linux" ]; then
    if command -v systemctl >/dev/null 2>&1; then
        mkdir -p "$SYSTEMD_DIR"
        cat > "$SYSTEMD_UNIT" <<EOF
[Unit]
Description=Mcode Headless Remote Worker ($NAME)
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
ExecStart="$MCODE_BIN" --serve --relay "$RELAY" --key-file "$KEY_FILE" --name "$NAME"
Restart=always
RestartSec=3
Environment=PATH=$HOME/.local/bin:/usr/local/bin:/usr/bin:/bin

[Install]
WantedBy=default.target
EOF
        systemctl --user daemon-reload
        systemctl --user enable --now mcode-worker.service
        systemctl --user restart mcode-worker.service
        if command -v loginctl >/dev/null 2>&1; then
            loginctl enable-linger "$(id -un)" 2>/dev/null || true
        fi
        SERVICE_NOTE="systemd user service (mcode-worker.service)"
    else
        nohup "$MCODE_BIN" --serve --relay "$RELAY" --key-file "$KEY_FILE" --name "$NAME" > "$LOG_FILE" 2>&1 &
        SERVICE_NOTE="background process (logs: $LOG_FILE)"
    fi
else
    echo "Unsupported OS: $OS_RAW" >&2
    exit 1
fi

echo ""
echo "================================================================"
echo "  Mcode Worker installed and running!"
echo "================================================================"
echo "  Binary  : $MCODE_BIN"
echo "  Worker  : $NAME"
echo "  Relay   : $RELAY"
echo "  Service : $SERVICE_NOTE"
echo "  Updates : Automatic daily check & self-update (when idle)"
echo ""
echo "  Open Mcode on another machine -> Settings -> Remote -> '$NAME' will appear."
echo "  To uninstall later: re-run with --uninstall"
echo "================================================================"
