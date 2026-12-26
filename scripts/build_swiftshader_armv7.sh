#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SS_ORIG="${ROOT}/.sources/swiftshader"
SS_SRC="${ROOT}/build/swiftshader-src"
NDK="${ROOT}/.sources/android-ndk-r19c"
CORE_INC="${ROOT}/.sources/aosp-kitkat-core/include"
HW_INC="${ROOT}/.sources/aosp-kitkat-libhardware/include"
PATCH_DIR="${ROOT}/graphics/swiftshader/patches"
GEN_NINJA="${ROOT}/graphics/swiftshader/gen_ninja.py"
APIS="${1:-19 16}"

# 1. Stage clean build copy without touching .sources/
if [[ ! -d "${SS_SRC}/src" ]]; then
    echo "=== Staging SwiftShader source to ${SS_SRC} ==="
    mkdir -p "${SS_SRC}/third_party"
    cp -a "${SS_ORIG}/src" "${SS_SRC}/src"
    cp -a "${SS_ORIG}/include" "${SS_SRC}/include"
    cp -a "${SS_ORIG}/third_party/subzero" "${SS_SRC}/third_party/subzero"
    cp -a "${SS_ORIG}/third_party/llvm-subzero" "${SS_SRC}/third_party/llvm-subzero"
fi

# 2. Apply patches idempotently if any exist
if [[ -d "${PATCH_DIR}" ]]; then
    for p in "${PATCH_DIR}"/*.patch; do
        [[ -e "$p" ]] || continue
        if patch -d "${SS_SRC}" -p1 --dry-run -s < "$p" >/dev/null 2>&1; then
            echo "=== Applying patch $(basename "$p") ==="
            patch -d "${SS_SRC}" -p1 < "$p"
        elif patch -d "${SS_SRC}" -p1 --dry-run -R -s < "$p" >/dev/null 2>&1; then
            echo "=== Patch $(basename "$p") already applied ==="
        else
            echo "ERROR: patch $(basename "$p") does not apply cleanly!" >&2
            exit 1
        fi
    done
fi

# 3. Build for each requested API level using -j2
for API in ${APIS}; do
    echo "=== Building SwiftShader (Subzero ARM32) for API ${API} ==="
    SYSLIBS="${ROOT}/build/shims/syslibs-api${API}"
    BDIR="${ROOT}/build/swiftshader-api${API}"
    ODIR="${ROOT}/build/shims/api${API}/egl"
    mkdir -p "${BDIR}" "${ODIR}"

    python3 "${GEN_NINJA}" \
        --src "${SS_SRC}" \
        --api "${API}" \
        --ndk "${NDK}" \
        --core-inc "${CORE_INC}" \
        --hw-inc "${HW_INC}" \
        --syslibs "${SYSLIBS}" \
        --build-dir "${BDIR}" \
        --out-dir "${ODIR}"

    ninja -C "${BDIR}" -j2

    # Write egl.cfg selecting SwiftShader as hardware-slot EGL driver (with Android fallback).
    # API 16 libEGL.so compares String8("android") pointer != stack buffer and always
    # keeps the LAST line of egl.cfg, so "0 0 android" MUST precede "0 1 swiftshader".
    if [[ "${API}" -le 17 ]]; then
        printf '0 0 android\n0 1 swiftshader\n' > "${ODIR}/egl.cfg"
    else
        printf '0 1 swiftshader\n0 0 android\n' > "${ODIR}/egl.cfg"
    fi
    echo "=== API ${API} SwiftShader build COMPLETE ==="
    ls -lh "${ODIR}"
done
