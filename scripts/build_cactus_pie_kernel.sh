#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CLEAN_SRC="${ROOT}/.sources/kernel-certus-4.9.337"
WORK_SRC="${ROOT}/build/certus-4.9.337-src"
OUT_DIR="${ROOT}/build/certus-4.9.337-out"
SHARED_PATCH_DIR="${ROOT}/kernel/patches-4.9"
CERTUS_PATCH_DIR="${SHARED_PATCH_DIR}/cactus-pie-4.9.337"
FRAGMENT="${ROOT}/kernel/targets/cactus/certus_4.9.337_backdroid.fragment"
GCC_CROSS="${ROOT}/.sources/gcc-linaro-7.5/bin/aarch64-linux-gnu-"
NDK_CLANG="${ROOT}/.sources/android-ndk-r19c/toolchains/llvm/prebuilt/linux-x86_64/bin/clang"
COMPILER="${COMPILER:-gcc}"
JOBS=2

export ARCH=arm64

if [[ ! -d "${WORK_SRC}" ]]; then
    echo "[build_cactus_pie_kernel] Copying clean certus kernel source (excluding .git) to ${WORK_SRC}..."
    mkdir -p "${WORK_SRC}"
    if command -v rsync >/dev/null 2>&1; then
        rsync -a --exclude='.git' "${CLEAN_SRC}/" "${WORK_SRC}/"
    else
        tar -C "${CLEAN_SRC}" --exclude='.git' -cf - . | tar -C "${WORK_SRC}" -xf -
    fi
fi

# Overlay MT6765 CONSYS Wi-Fi drivers (wmt_drv + wmt_chrdev_wifi + wlan_drv_gen4m)
# from lotus-4.9.210-without_modules-q so they build directly into Image.gz-dtb.
CONN_SRC="${ROOT}/.sources/mt6765-connectivity-4.9/drivers/misc/mediatek/connectivity"
CONN_DST="${WORK_SRC}/drivers/misc/mediatek/connectivity"
if [[ -d "${CONN_SRC}/wlan" ]] && [[ ! -f "${CONN_DST}/wlan/core/gen4m/Makefile" ]]; then
    echo "[build_cactus_pie_kernel] Overlaying MT6765 connectivity/{common,wlan} drivers..."
    cp -a "${CONN_SRC}/Makefile" "${CONN_SRC}/Kconfig" "${CONN_DST}/"
    rm -rf "${CONN_DST}/common" "${CONN_DST}/wlan"
    cp -a "${CONN_SRC}/common" "${CONN_SRC}/wlan" "${CONN_DST}/"
fi

# Apply shared Linux 4.9 BackDroid patches that apply cleanly to certus-4.9.337.
# - Skip shared 0001: replaced by cactus-pie-4.9.337/0001 (adds -DBINDER_IPC_32BIT=1
#   in drivers/android/Makefile for both binder.c and binder_alloc.c + Kconfig hunk).
# - Skip 0003: certus-4.9.337 already provides drivers/staging/android/alarm-dev.c
#   with CONFIG_COMPAT alarm_compat_ioctl.
# - Skip qemu-virt/0005: virtio-gpu only.
SHARED_PATCHES=(
    "0002-staging-android-logger-4.9.patch"
    "0004-fbdev-compat-and-backdroid-config.patch"
)

for pname in "${SHARED_PATCHES[@]}"; do
    p="${SHARED_PATCH_DIR}/${pname}"
    if [[ ! -f "${p}" ]]; then
        echo "[ERROR] Missing patch: ${p}"
        exit 1
    fi
    if patch -d "${WORK_SRC}" -p1 -R --dry-run --silent < "${p}" >/dev/null 2>&1; then
        echo "[build_cactus_pie_kernel] Shared patch already applied: ${pname}"
    else
        echo "[build_cactus_pie_kernel] Applying shared patch: ${pname}"
        patch -d "${WORK_SRC}" -p1 < "${p}"
    fi
done

if [[ -d "${CERTUS_PATCH_DIR}" ]]; then
    for p in "${CERTUS_PATCH_DIR}"/*.patch; do
        [[ -e "${p}" ]] || continue
        pname="$(basename "${p}")"
        if patch -d "${WORK_SRC}" -p1 -R --dry-run --silent < "${p}" >/dev/null 2>&1; then
            echo "[build_cactus_pie_kernel] Certus patch already applied: ${pname}"
        else
            echo "[build_cactus_pie_kernel] Applying certus patch: ${pname}"
            patch -d "${WORK_SRC}" -p1 < "${p}"
        fi
    done
fi

MAKE_ARGS=(
    ARCH=arm64
    HOSTCFLAGS="-O2 -fcommon"
)

if [[ "${COMPILER}" == "clang" ]]; then
    echo "[build_cactus_pie_kernel] Using NDK r19c Clang: ${NDK_CLANG}"
    MAKE_ARGS+=(
        CC="${NDK_CLANG}"
        CLANG_TRIPLE=aarch64-linux-gnu-
        CROSS_COMPILE="${GCC_CROSS}"
    )
    export CROSS_COMPILE="${GCC_CROSS}"
else
    echo "[build_cactus_pie_kernel] Using Linaro GCC 7.5: ${GCC_CROSS}gcc"
    MAKE_ARGS+=(
        CROSS_COMPILE="${GCC_CROSS}"
    )
    export CROSS_COMPILE="${GCC_CROSS}"
fi

mkdir -p "${OUT_DIR}"

if [[ ! -f "${OUT_DIR}/.config" ]] || [[ "${FORCE_CONFIG:-0}" == "1" ]] || ! grep -q "^CONFIG_MTK_BATTERY_KERNEL_FG=y$" "${OUT_DIR}/.config"; then
    echo "[build_cactus_pie_kernel] Generating base certus_defconfig..."
    make -C "${WORK_SRC}" O="${OUT_DIR}" "${MAKE_ARGS[@]}" -j"${JOBS}" certus_defconfig

    echo "[build_cactus_pie_kernel] Merging BackDroid fragment ${FRAGMENT}..."
    KCONFIG_CONFIG="${OUT_DIR}/.config" "${WORK_SRC}/scripts/kconfig/merge_config.sh" \
        -m -O "${OUT_DIR}" "${OUT_DIR}/.config" "${FRAGMENT}"

    echo "[build_cactus_pie_kernel] Running olddefconfig..."
    make -C "${WORK_SRC}" O="${OUT_DIR}" "${MAKE_ARGS[@]}" -j"${JOBS}" olddefconfig
else
    echo "[build_cactus_pie_kernel] Reusing existing ${OUT_DIR}/.config (set FORCE_CONFIG=1 to regenerate)"
fi

echo "[build_cactus_pie_kernel] Verifying required config options..."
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
    CONFIG_USB_CONFIGFS
    CONFIG_USB_CONFIGFS_F_FS
    CONFIG_USB_F_FS
    CONFIG_SECURITY_SELINUX
    CONFIG_SECURITY_SELINUX_DEVELOP
    CONFIG_SECURITY_SELINUX_BOOTPARAM
    CONFIG_EXT4_FS
    CONFIG_EXT4_FS_SECURITY
    CONFIG_IKCONFIG
    CONFIG_IKCONFIG_PROC
    CONFIG_PSTORE
    CONFIG_PSTORE_CONSOLE
    CONFIG_PSTORE_RAM
    CONFIG_CMDLINE_EXTEND
    CONFIG_MTK_DTBO_FEATURE
    CONFIG_MTK_FB
    CONFIG_BUILD_ARM64_APPENDED_DTB_IMAGE
    CONFIG_MTK_RAM_CONSOLE_LEGACY_BOOTLOADER
    CONFIG_MTK_RAM_CONSOLE_USING_SRAM
    CONFIG_MTK_BATTERY_KERNEL_FG
    CONFIG_MTK_COMBO
    CONFIG_MTK_COMBO_CHIP_CONSYS_6765
    CONFIG_MTK_COMBO_WIFI
)

MISSING=0
for opt in "${REQUIRED_Y[@]}"; do
    if ! grep -q "^${opt}=y$" "${OUT_DIR}/.config"; then
        echo "[ERROR] Missing ${opt}=y"
        MISSING=1
    fi
done

REQUIRED_STR=(
    'CONFIG_ANDROID_BINDER_DEVICES="binder"'
    'CONFIG_CMDLINE="root=/dev/ram"'
    'CONFIG_ARCH_MTK_PROJECT="certus"'
    'CONFIG_CUSTOM_KERNEL_LCM="hx8394f_hd720_dsi_vdo_tianma ili9881c_hdp_dsi_vdo_ilitek_rt5081_boe ili9881c_hdp_dsi_vdo_ilitek_rt5081_ebbg"'
    'CONFIG_LCM_HEIGHT="1440"'
    'CONFIG_LCM_WIDTH="720"'
    'CONFIG_BUILD_ARM64_APPENDED_DTB_IMAGE_NAMES="mediatek/mt6765"'
)
for entry in "${REQUIRED_STR[@]}"; do
    if ! grep -qxF "${entry}" "${OUT_DIR}/.config"; then
        echo "[ERROR] Missing ${entry}"
        MISSING=1
    fi
done

if ! grep -qxF 'CONFIG_CMDLINE_BOOTLOADER_FILTER="skip_initramfs ro rootwait init= root="' "${OUT_DIR}/.config"; then
    echo "[WARN] CONFIG_CMDLINE_BOOTLOADER_FILTER not defined in certus-4.9.337 Kconfig (dropped by olddefconfig)"
fi

for bad in CONFIG_ANDROID_BINDERFS CONFIG_LTO CONFIG_LTO_CLANG CONFIG_ANDROID_PARANOID_NETWORK; do
    if grep -q "^${bad}=y$" "${OUT_DIR}/.config"; then
        echo "[ERROR] ${bad} must be disabled!"
        MISSING=1
    fi
done

if [[ "${MISSING}" -ne 0 ]]; then
    exit 1
fi

echo "[build_cactus_pie_kernel] DTB/DTBO config entries:"
grep -E "^CONFIG_(MTK_DTBO_FEATURE|BUILD_ARM64_(APPENDED_)?(DTB|KERNEL))" "${OUT_DIR}/.config" || true

# Skip DrvGen.py (requires Python 2) and certus.dtb overlay compilation at make time
# while keeping CONFIG_MTK_DTBO_FEATURE=y and CONFIG_BUILD_ARM64_DTB_OVERLAY_IMAGE_NAMES
# intact in .config / autoconf.h for MT6765 C drivers (stock odmdtbo is untouched).
# Only mediatek/mt6765.dtb is built and appended to Image.gz-dtb.
echo "[build_cactus_pie_kernel] Building Image.gz-dtb with -j${JOBS}..."
make -C "${WORK_SRC}" O="${OUT_DIR}" "${MAKE_ARGS[@]}" \
    DRVGEN_FILE_LIST= \
    PROJ_DTB_NAMES= \
    PROJ_DTB_FILES= \
    CONFIG_BUILD_ARM64_DTB_OVERLAY_IMAGE=n \
    CONFIG_WLAN_DRV_BUILD_IN=y \
    -j"${JOBS}" Image.gz-dtb

if [[ ! -f "${OUT_DIR}/arch/arm64/boot/Image.gz-dtb" ]]; then
    echo "[ERROR] Expected ${OUT_DIR}/arch/arm64/boot/Image.gz-dtb not produced"
    exit 1
fi

echo "[build_cactus_pie_kernel] Build complete: ${OUT_DIR}/arch/arm64/boot/Image.gz-dtb"
ls -lh "${OUT_DIR}/arch/arm64/boot/Image" "${OUT_DIR}/arch/arm64/boot/Image.gz" "${OUT_DIR}/arch/arm64/boot/Image.gz-dtb" "${OUT_DIR}/arch/arm64/boot/dts/mediatek/"*.dtb 2>/dev/null || true
