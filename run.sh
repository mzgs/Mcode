#!/bin/sh
set -eu

cd -- "$(dirname -- "$0")"
BUILD_DIR="${BUILD_DIR:-build}"
BUILD_CONFIG="${BUILD_CONFIG:-Release}"

# Keep dev runs isolated from ~/.mcode unless the caller sets APP_SETTINGS_PATH.
if [ -z "${APP_SETTINGS_PATH:-}" ]; then
    case "$BUILD_DIR" in
        /*) DEV_DATA_DIR="$BUILD_DIR/dev-data" ;;
        *)  DEV_DATA_DIR="$PWD/$BUILD_DIR/dev-data" ;;
    esac
    APP_SETTINGS_PATH="$DEV_DATA_DIR/settings.json"
fi
export APP_SETTINGS_PATH

if [ ! -f "$BUILD_DIR/CMakeCache.txt" ]; then
    cmake -S . -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE="$BUILD_CONFIG"
fi
exec cmake --build "$BUILD_DIR" --config "$BUILD_CONFIG" --target run --parallel
