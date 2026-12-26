#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CLEAN_SRC="${ROOT}/.sources/kernel-cactus-4.9"
WORK_SRC="${ROOT}/build/cactus-kernel-src"
OUT_DIR="${ROOT}/build/cactus-kernel"
PATCH_DIR="${ROOT}/kernel/patches-4.9"
CACTUS_PATCH_DIR="${PATCH_DIR}/cactus"
FRAGMENT="${ROOT}/kernel/targets/cactus/cactus_backdroid.fragment"
CROSS_COMPILE="${ROOT}/.sources/gcc-linaro-7.5/bin/aarch64-linux-gnu-"
JOBS=2

export ARCH=arm64
export CROSS_COMPILE

if [[ ! -d "${WORK_SRC}" ]]; then
    echo "[build_cactus_kernel] Copying clean cactus kernel source to ${WORK_SRC}..."
    cp -a "${CLEAN_SRC}" "${WORK_SRC}"
fi

# Apply shared Linux 4.9 BackDroid patches needed for cactus.
# Explicitly skip 0003 (cactus already provides drivers/staging/android/alarm-dev.c
# with CONFIG_COMPAT alarm_compat_ioctl) and qemu-virt/0005 (virtio-gpu only).
PATCHES=(
    "0001-android-binder-32bit-ipc-on-arm64.patch"
    "0002-staging-android-logger-4.9.patch"
    "0004-fbdev-compat-and-backdroid-config.patch"
)

for pname in "${PATCHES[@]}"; do
    p="${PATCH_DIR}/${pname}"
    if [[ ! -f "${p}" ]]; then
        echo "[ERROR] Missing patch: ${p}"
        exit 1
    fi
    if patch -d "${WORK_SRC}" -p1 -R --dry-run --silent < "${p}" >/dev/null 2>&1; then
        echo "[build_cactus_kernel] Patch already applied: ${pname}"
    else
        echo "[build_cactus_kernel] Applying patch: ${pname}"
        patch -d "${WORK_SRC}" -p1 < "${p}"
    fi
done

if [[ -d "${CACTUS_PATCH_DIR}" ]]; then
    for p in "${CACTUS_PATCH_DIR}"/*.patch; do
        [[ -e "${p}" ]] || continue
        pname="$(basename "${p}")"
        if patch -d "${WORK_SRC}" -p1 -R --dry-run --silent < "${p}" >/dev/null 2>&1; then
            echo "[build_cactus_kernel] Cactus patch already applied: ${pname}"
        else
            echo "[build_cactus_kernel] Applying cactus patch: ${pname}"
            patch -d "${WORK_SRC}" -p1 < "${p}"
        fi
    done
fi

mkdir -p "${OUT_DIR}"

if [[ ! -f "${OUT_DIR}/.config" ]] || [[ "${FORCE_CONFIG:-0}" == "1" ]]; then
    echo "[build_cactus_kernel] Generating base cactus_defconfig..."
    make -C "${WORK_SRC}" O="${OUT_DIR}" ARCH=arm64 CROSS_COMPILE="${CROSS_COMPILE}" -j"${JOBS}" cactus_defconfig

    echo "[build_cactus_kernel] Merging BackDroid fragment ${FRAGMENT}..."
    KCONFIG_CONFIG="${OUT_DIR}/.config" "${WORK_SRC}/scripts/kconfig/merge_config.sh" \
        -m -O "${OUT_DIR}" "${OUT_DIR}/.config" "${FRAGMENT}"

    echo "[build_cactus_kernel] Running olddefconfig..."
    # Disable MTK_DTBO_FEATURE / BUILD_ARM64_DTB_OVERLAY_IMAGE when building Image.gz-dtb:
    # MTK's DrvGen.py & multiple_dtbo.py require Python 2 and only generate cactus/cust.dtsi
    # and odmdtbo.img (separate partition); Image.gz-dtb only appends mediatek/mt6765.dtb.
    "${WORK_SRC}/scripts/config" --file "${OUT_DIR}/.config" \
        --disable CONFIG_MTK_DTBO_FEATURE \
        --disable CONFIG_BUILD_ARM64_DTB_OVERLAY_IMAGE \
        --enable CONFIG_MAILBOX \
        --enable CONFIG_MTK_CMDQ_MBOX
    make -C "${WORK_SRC}" O="${OUT_DIR}" ARCH=arm64 CROSS_COMPILE="${CROSS_COMPILE}" -j"${JOBS}" olddefconfig
else
    echo "[build_cactus_kernel] Reusing existing ${OUT_DIR}/.config (set FORCE_CONFIG=1 to regenerate)"
    if ! grep -q "^CONFIG_MAILBOX=y$" "${OUT_DIR}/.config" || ! grep -q "^CONFIG_MTK_CMDQ_MBOX=y$" "${OUT_DIR}/.config"; then
        "${WORK_SRC}/scripts/config" --file "${OUT_DIR}/.config" \
            --enable CONFIG_MAILBOX \
            --enable CONFIG_MTK_CMDQ_MBOX
        make -C "${WORK_SRC}" O="${OUT_DIR}" ARCH=arm64 CROSS_COMPILE="${CROSS_COMPILE}" -j"${JOBS}" olddefconfig
    fi
fi

echo "[build_cactus_kernel] Verifying required config options..."
REQUIRED_Y=(
    CONFIG_COMPAT
    CONFIG_ARMV8_DEPRECATED
    CONFIG_SWP_EMULATION
    CONFIG_CP15_BARRIER_EMULATION
    CONFIG_SETEND_EMULATION
    CONFIG_ANDROID
    CONFIG_ANDROID_BINDER_IPC
    CONFIG_ANDROID_BINDER_IPC_32BIT
    CONFIG_STAGING
    CONFIG_ASHMEM
    CONFIG_ANDROID_LOGGER
    CONFIG_ANDROID_INTF_ALARM_DEV
    CONFIG_SECURITY_SELINUX
    CONFIG_SECURITY_SELINUX_DEVELOP
    CONFIG_SECURITY_SELINUX_BOOTPARAM
    CONFIG_MTK_FB
    CONFIG_EXT4_FS
    CONFIG_EXT4_FS_SECURITY
    CONFIG_BUILD_ARM64_APPENDED_DTB_IMAGE
)

MISSING=0
for opt in "${REQUIRED_Y[@]}"; do
    if ! grep -q "^${opt}=y$" "${OUT_DIR}/.config"; then
        echo "[ERROR] Missing ${opt}=y"
        MISSING=1
    fi
done

if ! grep -q '^CONFIG_ANDROID_BINDER_DEVICES="binder"$' "${OUT_DIR}/.config"; then
    echo "[ERROR] Expected CONFIG_ANDROID_BINDER_DEVICES=\"binder\""
    MISSING=1
fi

if grep -q "^CONFIG_ANDROID_PARANOID_NETWORK=y$" "${OUT_DIR}/.config"; then
    echo "[ERROR] CONFIG_ANDROID_PARANOID_NETWORK must be disabled!"
    MISSING=1
fi

echo "[build_cactus_kernel] DTB config entries:"
grep -E "^CONFIG_BUILD_ARM64_(APPENDED_)?DTB" "${OUT_DIR}/.config" || true

if [[ "${MISSING}" -ne 0 ]]; then
    exit 1
fi

echo "[build_cactus_kernel] All required options verified."
echo "[build_cactus_kernel] Building Image.gz-dtb with -j${JOBS}..."
make -C "${WORK_SRC}" O="${OUT_DIR}" ARCH=arm64 CROSS_COMPILE="${CROSS_COMPILE}" \
    HOSTCFLAGS="-O2 -fcommon" \
    DRVGEN_FILE_LIST= DTB_OVERLAY_IMAGE_TAGERT= \
    -j"${JOBS}" Image.gz-dtb

if [[ ! -f "${OUT_DIR}/arch/arm64/boot/Image.gz-dtb" ]]; then
    echo "[ERROR] Expected ${OUT_DIR}/arch/arm64/boot/Image.gz-dtb not produced"
    exit 1
fi

cp -f "${OUT_DIR}/arch/arm64/boot/Image.gz-dtb" "${OUT_DIR}/Image.gz-dtb"
echo "[build_cactus_kernel] Build complete: ${OUT_DIR}/Image.gz-dtb"
ls -lh "${OUT_DIR}/Image.gz-dtb" "${OUT_DIR}/arch/arm64/boot/Image.gz" "${OUT_DIR}/arch/arm64/boot/dts/mediatek/"*.dtb 2>/dev/null || true
