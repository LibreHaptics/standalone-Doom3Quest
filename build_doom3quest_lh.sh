#!/usr/bin/env bash
# =============================================================================
# Build & Verification Script for Doom3Quest + LibreHaptics (Meta Quest arm64-v8a)
# =============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_TYPE="${1:-Release}" # Release or Debug
VERSION_NAME="1.4.8.2"

export JAVA_HOME="${JAVA_HOME:-${HOME}/Android/Jdk17}"
export ANDROID_HOME="${ANDROID_HOME:-${HOME}/Android/Sdk}"
export ANDROID_SDK_ROOT="${ANDROID_HOME}"

echo "=== [1/4] Compiling & running native C++17 unit + UDP loopback tests ==="
TEST_BIN="${ROOT_DIR}/build_test_lh_doom3quest"
g++ -std=c++17 -Wall -Wextra -Werror -O2 -DLH_STANDALONE_TEST \
    -I"${ROOT_DIR}/app/src/main/jni/d3es-multithread-master/neo/game" \
    "${ROOT_DIR}/test_lh_doom3quest.cpp" \
    "${ROOT_DIR}/app/src/main/jni/d3es-multithread-master/neo/game/VrLibreHaptics.cpp" \
    -lm -o "${TEST_BIN}"
"${TEST_BIN}"
rm -f "${TEST_BIN}"

echo ""
echo "=== [2/4] Building Doom3Quest APK (${BUILD_TYPE}, arm64-v8a) ==="
BUILD_ROOT="${ROOT_DIR}"
MIRROR_DIR=""
if [[ "${ROOT_DIR}" == *" "* ]]; then
    MIRROR_DIR="${HOME}/.cache/doom3quest_lh_build"
    mkdir -p "${MIRROR_DIR}"
    rsync -a --delete \
        --exclude='.git' \
        --exclude='app/build' \
        --exclude='app/.cxx' \
        --exclude='.gradle' \
        "${ROOT_DIR}/" "${MIRROR_DIR}/"
    BUILD_ROOT="${MIRROR_DIR}"
fi

pushd "${BUILD_ROOT}" >/dev/null
chmod +x ./gradlew
./gradlew PackVrSupportPK4 "assemble${BUILD_TYPE}" --no-daemon "${@:2}"
popd >/dev/null

APK_LOWER="$(echo "${BUILD_TYPE}" | tr '[:upper:]' '[:lower:]')"
BUILT_APK="${BUILD_ROOT}/app/build/outputs/apk/${APK_LOWER}/app-${APK_LOWER}.apk"
if [[ ! -f "${BUILT_APK}" ]]; then
    BUILT_APK="$(find "${BUILD_ROOT}/app/build/outputs/apk/${APK_LOWER}" -maxdepth 1 -name "*.apk" | head -n 1 || true)"
fi

if [[ -z "${BUILT_APK}" || ! -f "${BUILT_APK}" ]]; then
    echo "ERROR: Expected APK not found under ${BUILD_ROOT}/app/build/outputs/apk/${APK_LOWER}" >&2
    find "${BUILD_ROOT}/app/build/outputs/apk" -name "*.apk" 2>/dev/null || true
    exit 1
fi

APK_PATH="${ROOT_DIR}/app/build/outputs/apk/${APK_LOWER}/$(basename "${BUILT_APK}")"
if [[ -n "${MIRROR_DIR}" ]]; then
    mkdir -p "$(dirname "${APK_PATH}")"
    cp -f "${BUILT_APK}" "${APK_PATH}"
fi

echo ""
echo "=== [3/4] Staging release artifact ==="
FINAL_APK="${APK_PATH}"
if [[ "${APK_LOWER}" == "release" ]]; then
    RELEASE_COPY="${ROOT_DIR}/Doom3Quest-${VERSION_NAME}-arm64.apk"
    cp -f "${APK_PATH}" "${RELEASE_COPY}"
    FINAL_APK="${RELEASE_COPY}"
    echo "Copied release APK to: ${RELEASE_COPY}"
fi

echo ""
echo "=== [4/4] Verifying APK contents, signature & LibreHaptics symbols in libd3es_game.so ==="
ls -lh "${FINAL_APK}"

APK_LISTING="$(unzip -l "${FINAL_APK}")"

echo "Native arm64-v8a libraries:"
grep -E "lib/arm64-v8a/.*\.so$" <<< "${APK_LISTING}"
grep -q "lib/arm64-v8a/libdoom3.so" <<< "${APK_LISTING}" || { echo "ERROR: Missing libdoom3.so in APK!" >&2; exit 1; }
grep -q "lib/arm64-v8a/libd3es_game.so" <<< "${APK_LISTING}" || { echo "ERROR: Missing libd3es_game.so in APK!" >&2; exit 1; }

echo "Bundled VR support .pk4 assets:"
grep -E "assets/.*\.pk4$" <<< "${APK_LISTING}"
for pk4 in pak399.pk4 pak399roe.pk4 pak399lm.pk4 pak399cd.pk4 pak399d2.pk4 pak399tfp.pk4; do
    grep -q "assets/${pk4}" <<< "${APK_LISTING}" || { echo "ERROR: Missing assets/${pk4} in APK!" >&2; exit 1; }
done

APKSIGNER_BIN="${ANDROID_HOME}/build-tools/34.0.0/apksigner"
if [[ ! -x "${APKSIGNER_BIN}" ]]; then
    APKSIGNER_BIN="$(find "${ANDROID_HOME}/build-tools" -name apksigner | sort -V | tail -n 1)"
fi
echo "Verifying APK signature with ${APKSIGNER_BIN}:"
PATH="${JAVA_HOME}/bin:${PATH}" "${APKSIGNER_BIN}" verify --verbose --print-certs "${FINAL_APK}"

TMP_SO_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_SO_DIR}"' EXIT
unzip -q -j "${FINAL_APK}" "lib/arm64-v8a/libd3es_game.so" -d "${TMP_SO_DIR}"

NM_BIN="$(find "${ANDROID_HOME}/ndk" -path "*/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-nm" | sort -V | tail -n 1)"
echo "Checking LibreHaptics symbols in libd3es_game.so (${NM_BIN}):"
LH_SYMS="$("${NM_BIN}" -D "${TMP_SO_DIR}/libd3es_game.so" 2>/dev/null | grep -E "LH_D3Q_|lh_udp_" || true)"
if [[ -z "${LH_SYMS}" ]]; then
    LH_SYMS="$("${NM_BIN}" "${TMP_SO_DIR}/libd3es_game.so" 2>/dev/null | grep -E "LH_D3Q_|lh_udp_" || true)"
fi
if [[ -z "${LH_SYMS}" ]]; then
    echo "ERROR: No LH_D3Q_* or lh_udp_* symbols found in libd3es_game.so!" >&2
    exit 1
fi
echo "${LH_SYMS}" | head -n 25
echo "Total matching LibreHaptics symbols: $(echo "${LH_SYMS}" | wc -l)"

echo ""
echo "[OK] Doom3Quest + LibreHaptics APK ready at:"
echo "     ${FINAL_APK}"
