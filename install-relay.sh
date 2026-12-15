#!/bin/sh
set -eu

# Install or update the self-hosted Mcode Relay server on a Linux VPS.
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/mzgs/Mcode/main/install-relay.sh | sudo sh
#   curl -fsSL https://raw.githubusercontent.com/mzgs/Mcode/main/install-relay.sh | sudo sh -s -- --rotate-key
#
# Environment overrides:
#   PORT        TCP port to listen on (default: 7420)
#   BIND        Bind address (default: 0.0.0.0)
#   REPO        GitHub "owner/repo" (default: mzgs/Mcode)
#   REF         Git branch/tag for source build fallback (default: main)
#   VERSION     Optional GitHub Release tag for prebuilt binary
#   ROTATE_KEY  Set to 1 to replace an existing auth key

REPO="${REPO:-mzgs/Mcode}"
REF="${REF:-main}"
VERSION="${VERSION:-}"
PORT="${PORT:-7420}"
BIND="${BIND:-0.0.0.0}"
ROTATE_KEY="${ROTATE_KEY:-0}"
INSTALL_BIN="/usr/local/bin/mcode-relay"
CONFIG_DIR="/etc/mcode-relay"
KEY_FILE="$CONFIG_DIR/relay.key"
SERVICE_FILE="/etc/systemd/system/mcode-relay.service"
YYJSON_COMMIT="6447536015f3d600f3d65323b10976103b337ca7"

for arg in "$@"; do
    case "$arg" in
        --rotate-key) ROTATE_KEY=1 ;;
        --port=*)     PORT="${arg#*=}" ;;
        --bind=*)     BIND="${arg#*=}" ;;
        *)
            echo "Unknown option: $arg" >&2
            exit 2
            ;;
    esac
done

case "$PORT" in
    ''|*[!0-9]*)
        echo "Invalid PORT '$PORT' (expected 1-65535)." >&2
        exit 1
        ;;
esac
if [ "$PORT" -lt 1 ] || [ "$PORT" -gt 65535 ]; then
    echo "Invalid PORT '$PORT' (expected 1-65535)." >&2
    exit 1
fi

if [ "$(id -u)" -ne 0 ]; then
    echo "Please run as root (e.g. pipe into 'sudo sh')." >&2
    exit 1
fi

if ! command -v curl >/dev/null 2>&1; then
    echo "curl is required to install mcode-relay." >&2
    exit 1
fi

OS_RAW="$(uname -s)"
ARCH_RAW="$(uname -m)"
if [ "$OS_RAW" != "Linux" ]; then
    echo "install-relay.sh is intended for Linux servers (detected: $OS_RAW)." >&2
    exit 1
fi

case "$ARCH_RAW" in
    x86_64|amd64)  ARCH="x64" ;;
    aarch64|arm64) ARCH="arm64" ;;
    *)             ARCH="$ARCH_RAW" ;;
esac

TMPDIR="$(mktemp -d)"
cleanup() {
    rm -rf "$TMPDIR"
}
trap cleanup EXIT INT TERM

install_prebuilt() {
    tag="$VERSION"
    if [ -z "$tag" ]; then
        latest="$(curl -fsSLI --proto =https --proto-redir =https --tlsv1.2 \
            -o /dev/null -w '%{url_effective}' "https://github.com/$REPO/releases/latest" 2>/dev/null || true)"
        case "$latest" in
            https://github.com/*/releases/tag/*) tag="${latest##*/releases/tag/}" ;;
            *) return 1 ;;
        esac
    fi
    asset="mcode-relay-${tag}-linux-${ARCH}.tar.gz"
    url="https://github.com/$REPO/releases/download/$tag/$asset"
    if curl -fsSL --proto =https --proto-redir =https --tlsv1.2 "$url" -o "$TMPDIR/relay.tar.gz" 2>/dev/null; then
        tar -xzf "$TMPDIR/relay.tar.gz" -C "$TMPDIR"
        if [ -f "$TMPDIR/mcode-relay" ]; then
            install -m 0755 "$TMPDIR/mcode-relay" "$INSTALL_BIN"
            return 0
        fi
    fi
    return 1
}

find_compiler() {
    for cand in cc gcc clang; do
        if command -v "$cand" >/dev/null 2>&1; then
            printf '%s' "$cand"
            return 0
        fi
    done
    return 1
}

install_compiler() {
    echo "No prebuilt binary found for this release; installing gcc to build mcode-relay..."
    if command -v apt-get >/dev/null 2>&1; then
        DEBIAN_FRONTEND=noninteractive apt-get update -qq
        DEBIAN_FRONTEND=noninteractive apt-get install -y -qq gcc libc6-dev
    elif command -v dnf >/dev/null 2>&1; then
        dnf install -y -q gcc glibc-devel
    elif command -v yum >/dev/null 2>&1; then
        yum install -y -q gcc glibc-devel
    elif command -v apk >/dev/null 2>&1; then
        apk add --no-cache gcc musl-dev
    elif command -v pacman >/dev/null 2>&1; then
        pacman -Sy --noconfirm gcc
    elif command -v zypper >/dev/null 2>&1; then
        zypper --non-interactive install -y gcc glibc-devel
    else
        return 1
    fi
}

build_from_source() {
    CC_BIN="$(find_compiler || true)"
    if [ -z "$CC_BIN" ]; then
        install_compiler || true
        CC_BIN="$(find_compiler || true)"
    fi
    if [ -z "$CC_BIN" ]; then
        echo "No prebuilt binary found and could not install a C compiler (cc/gcc/clang)." >&2
        echo "Install gcc manually and re-run." >&2
        exit 1
    fi

    echo "Building mcode-relay from source ($REPO@$REF)..."
    mkdir -p "$TMPDIR/src/remote" "$TMPDIR/src/mcode" "$TMPDIR/yyjson"
    RAW="https://raw.githubusercontent.com/$REPO/$REF"
    for f in \
        src/remote/mcode_crypto.h \
        src/remote/mcode_crypto.c \
        src/remote/mcode_net.h \
        src/remote/mcode_net.c \
        src/remote/mcode_relay.h \
        src/remote/mcode_relay.c \
        src/remote/mcode_relay_main.c \
        src/mcode/mcode_thread.h
    do
        curl -fsSL --proto =https --proto-redir =https --tlsv1.2 "$RAW/$f" -o "$TMPDIR/$f"
    done

    YYRAW="https://raw.githubusercontent.com/ibireme/yyjson/$YYJSON_COMMIT/src"
    curl -fsSL --proto =https --proto-redir =https --tlsv1.2 "$YYRAW/yyjson.h" -o "$TMPDIR/yyjson/yyjson.h"
    curl -fsSL --proto =https --proto-redir =https --tlsv1.2 "$YYRAW/yyjson.c" -o "$TMPDIR/yyjson/yyjson.c"

    "$CC_BIN" -O2 -std=c99 -pthread \
        -I"$TMPDIR/src/remote" -I"$TMPDIR/src/mcode" -I"$TMPDIR/yyjson" \
        "$TMPDIR/src/remote/mcode_crypto.c" \
        "$TMPDIR/src/remote/mcode_net.c" \
        "$TMPDIR/src/remote/mcode_relay.c" \
        "$TMPDIR/src/remote/mcode_relay_main.c" \
        "$TMPDIR/yyjson/yyjson.c" \
        -o "$TMPDIR/mcode-relay"

    install -m 0755 "$TMPDIR/mcode-relay" "$INSTALL_BIN"
}

echo "Installing mcode-relay..."
if ! install_prebuilt; then
    build_from_source
fi

# Create dedicated unprivileged user if possible
RUN_USER="root"
if command -v useradd >/dev/null 2>&1; then
    if ! id -u mcode-relay >/dev/null 2>&1; then
        useradd --system --no-create-home --shell /usr/sbin/nologin mcode-relay 2>/dev/null || \
        useradd --system --no-create-home --shell /bin/false mcode-relay 2>/dev/null || true
    fi
    if id -u mcode-relay >/dev/null 2>&1; then
        RUN_USER="mcode-relay"
    fi
fi

mkdir -p "$CONFIG_DIR"
chmod 0700 "$CONFIG_DIR"

if [ "$ROTATE_KEY" = "1" ] || [ ! -s "$KEY_FILE" ]; then
    umask 077
    "$INSTALL_BIN" --gen-key > "$KEY_FILE.tmp"
    mv "$KEY_FILE.tmp" "$KEY_FILE"
    chmod 0600 "$KEY_FILE"
fi

if [ "$RUN_USER" != "root" ]; then
    chown -R "$RUN_USER:$RUN_USER" "$CONFIG_DIR"
fi

AUTH_KEY="$(tr -d ' \t\r\n' < "$KEY_FILE")"

SERVICE_RUNNING=0
if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
    cat > "$SERVICE_FILE" <<EOF
[Unit]
Description=Mcode Encrypted Relay Server
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=$RUN_USER
ExecStart=$INSTALL_BIN --bind $BIND:$PORT --key-file $KEY_FILE
Restart=always
RestartSec=3
NoNewPrivileges=true
ProtectSystem=strict
ProtectHome=true
PrivateTmp=true

[Install]
WantedBy=multi-user.target
EOF
    systemctl daemon-reload
    systemctl enable mcode-relay >/dev/null 2>&1 || true
    systemctl restart mcode-relay
    SERVICE_RUNNING=1
fi

PUBLIC_IP="${PUBLIC_IP:-}"
if [ -z "$PUBLIC_IP" ]; then
    PUBLIC_IP="$(curl -fsSL -4 --max-time 3 https://api.ipify.org 2>/dev/null | tr -d ' \t\r\n' || true)"
    case "$PUBLIC_IP" in
        *[!0-9.]*|'') PUBLIC_IP="" ;;
    esac
fi
if [ -z "$PUBLIC_IP" ]; then
    PUBLIC_IP="$(curl -fsSL -4 --max-time 3 https://ifconfig.me/ip 2>/dev/null | tr -d ' \t\r\n' || true)"
    case "$PUBLIC_IP" in
        *[!0-9.]*|'') PUBLIC_IP="" ;;
    esac
fi
if [ -z "$PUBLIC_IP" ]; then
    PUBLIC_IP="$(hostname -I 2>/dev/null | awk '{print $1}' | tr -d ' \t\r\n' || true)"
fi
if [ -z "$PUBLIC_IP" ]; then
    PUBLIC_IP="<your-vps-ip>"
fi

echo ""
echo "================================================================"
if [ "$SERVICE_RUNNING" = "1" ]; then
    echo "  Mcode Relay is installed and running (systemd: mcode-relay)"
else
    echo "  Mcode Relay installed at $INSTALL_BIN"
fi
echo "================================================================"
echo ""
echo "  Relay Address : ${PUBLIC_IP}:${PORT}"
echo "  Auth Key      : ${AUTH_KEY}"
echo "  Key File      : ${KEY_FILE}"
echo ""
echo "  Install & connect on Windows (PowerShell):"
echo "    & ([scriptblock]::Create((irm https://raw.githubusercontent.com/$REPO/$REF/install-worker.ps1))) -Relay ${PUBLIC_IP}:${PORT} -Key ${AUTH_KEY} -Name win-pc"
echo ""
echo "  Install & connect on macOS / Linux:"
echo "    curl -fsSL https://raw.githubusercontent.com/$REPO/$REF/install-worker.sh | sh -s -- --relay ${PUBLIC_IP}:${PORT} --key ${AUTH_KEY} --name dev-box"
echo ""
echo "  Manage from Mcode desktop (Mac / Windows / Linux):"
echo "    Open Settings -> Remote -> enable Relay -> paste Address + Auth Key."
echo ""
if [ "$SERVICE_RUNNING" != "1" ]; then
    echo "  Start manually (systemd not detected):"
    echo "     $INSTALL_BIN --bind ${BIND}:${PORT} --key-file ${KEY_FILE}"
    echo ""
fi
if command -v ufw >/dev/null 2>&1 && ufw status 2>/dev/null | grep -qi "active"; then
    echo "  Note: UFW firewall is active. Allow port ${PORT} if needed:"
    echo "     sudo ufw allow ${PORT}/tcp"
    echo ""
fi
echo "  Keep your Auth Key private (anyone with it can control connected workers)."
echo "  Rotate key anytime with: ... | sudo sh -s -- --rotate-key"
echo "================================================================"
