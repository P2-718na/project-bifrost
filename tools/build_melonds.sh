#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MELON_DIR="${REPO_ROOT}/external/melonDS"
BUILD_DIR="${MELON_DIR}/build"
PATCH_FILE="${REPO_ROOT}/tools/melonds_bifrost_bridge.patch"
BRIDGE_DIR="${REPO_ROOT}/tools/melonds_bridge"
PINNED_TAG="1.1"
PINNED_COMMIT="b86390e4428bf38ce4c1ce0e9ca446d6d25955e8"

if [ ! -f "${MELON_DIR}/CMakeLists.txt" ]; then
    echo "[*] Cloning upstream melonDS tag ${PINNED_TAG} into external/melonDS..."
    mkdir -p "${REPO_ROOT}/external"
    git clone --depth 1 --branch "${PINNED_TAG}" https://github.com/melonDS-emu/melonDS.git "${MELON_DIR}"
fi

ACTUAL_COMMIT="$(git -C "${MELON_DIR}" rev-parse HEAD)"
if [ "${ACTUAL_COMMIT}" != "${PINNED_COMMIT}" ]; then
    echo "[!] WARNING: external/melonDS is at ${ACTUAL_COMMIT}, expected ${PINNED_COMMIT} (tag ${PINNED_TAG})"
fi

echo "[*] Checking Bifrost bridge patch on external/melonDS..."
if git -C "${MELON_DIR}" apply --reverse --check "${PATCH_FILE}" >/dev/null 2>&1; then
    echo "    Patch already applied."
else
    git -C "${MELON_DIR}" apply --check "${PATCH_FILE}"
    git -C "${MELON_DIR}" apply "${PATCH_FILE}"
    echo "    Patch applied cleanly."
fi

echo "[*] Configuring melonDS (Release, Ninja, LTO off)..."
cmake -S "${MELON_DIR}" -B "${BUILD_DIR}" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DENABLE_LTO_RELEASE=OFF \
    -DBIFROST_BRIDGE_DIR="${BRIDGE_DIR}"

echo "[*] Building melonDS..."
cmake --build "${BUILD_DIR}" --target melonDS -j"$(nproc)"
echo "[+] Built ${BUILD_DIR}/melonDS"
