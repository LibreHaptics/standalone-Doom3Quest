#!/usr/bin/env bash
# =============================================================================
# Quest Sideloading Helper for Doom3Quest + LibreHaptics
#
# Installs the built APK like standard Doom3Quest (com.drbeef.doom3quest).
# Optionally syncs retail Doom 3 (base/*.pk4) and Resurrection of Evil (d3xp/*.pk4)
# assets when invoked with --sync-assets.
# =============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
VERSION_NAME="1.4.8.2"
APK_STAGED="${ROOT_DIR}/Doom3Quest-${VERSION_NAME}-arm64.apk"
APK_RELEASE="${ROOT_DIR}/app/build/outputs/apk/release/app-release.apk"
APK_DEBUG="${ROOT_DIR}/app/build/outputs/apk/debug/app-debug.apk"
DOOM3_DIR="${DOOM3_DIR:-${HOME}/.local/share/Steam/steamapps/common/Doom 3}"

SYNC_ASSETS=false
APK_PATH=""

for arg in "$@"; do
    case "$arg" in
        --sync-assets) SYNC_ASSETS=true ;;
        --debug)       APK_PATH="${APK_DEBUG}" ;;
        --release)
            if [[ -f "${APK_STAGED}" ]]; then
                APK_PATH="${APK_STAGED}"
            else
                APK_PATH="${APK_RELEASE}"
            fi
            ;;
        -h|--help)
            echo "Usage: $0 [--release|--debug] [--sync-assets]"
            echo ""
            echo "Environment variables:"
            echo "  DOOM3_DIR   Path to retail Doom 3 install (default: ~/.local/share/Steam/steamapps/common/Doom 3)"
            exit 0
            ;;
        *)
            echo "Unknown option: $arg" >&2
            exit 1
            ;;
    esac
done

if [[ -z "${APK_PATH}" ]]; then
    if [[ -f "${APK_STAGED}" ]]; then
        APK_PATH="${APK_STAGED}"
    elif [[ -f "${APK_RELEASE}" ]]; then
        APK_PATH="${APK_RELEASE}"
    elif [[ -f "${APK_DEBUG}" ]]; then
        APK_PATH="${APK_DEBUG}"
    else
        echo "ERROR: No built APK found. Run ./build_doom3quest_lh.sh first." >&2
        exit 1
    fi
fi

echo "Checking connected ADB device..."
if ! adb get-state >/dev/null 2>&1; then
    echo "ERROR: No Meta Quest detected over ADB. Connect USB and accept the RSA prompt." >&2
    exit 1
fi

echo "Installing ${APK_PATH} ..."
if ! adb install -r "${APK_PATH}"; then
    echo ""
    echo "NOTE: If stock Doom3Quest from SideQuest is installed with a different signing key,"
    echo "uninstall it first (your retail .pk4 files and saves in /sdcard/Doom3Quest are kept):"
    echo "  adb uninstall com.drbeef.doom3quest && adb install \"${APK_PATH}\""
    exit 1
fi

if [[ "${SYNC_ASSETS}" == "true" ]]; then
    if [[ ! -d "${DOOM3_DIR}/base" ]]; then
        echo "ERROR: Retail Doom 3 'base' directory not found at ${DOOM3_DIR}/base" >&2
        echo "Set DOOM3_DIR=/path/to/Doom3 and re-run with --sync-assets." >&2
        exit 1
    fi

    echo "Ensuring /sdcard/Doom3Quest/base exists on Quest..."
    adb shell mkdir -p /sdcard/Doom3Quest/base
    echo "Pushing Doom 3 base/*.pk4 assets (this may take a few minutes)..."
    for f in "${DOOM3_DIR}"/base/pak*.pk4; do
        [[ -f "$f" ]] || continue
        echo "  -> $(basename "$f")"
        adb push "$f" /sdcard/Doom3Quest/base/
    done

    if [[ -d "${DOOM3_DIR}/d3xp" ]]; then
        echo "Found Resurrection of Evil (d3xp) — pushing d3xp/*.pk4..."
        adb shell mkdir -p /sdcard/Doom3Quest/d3xp
        for f in "${DOOM3_DIR}"/d3xp/pak*.pk4; do
            [[ -f "$f" ]] || continue
            echo "  -> d3xp/$(basename "$f")"
            adb push "$f" /sdcard/Doom3Quest/d3xp/
        done
    fi
fi

echo "[OK] Done! Start LibreHaptics Player Lite first, then launch Doom3Quest on your Quest."
