#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CLEAN_SRC="${ROOT}/.sources/linux-4.9.337"
WORK_SRC="${ROOT}/build/linux-4.9.337-src"
OUT_DIR="${ROOT}/build/qemu-kernel"
PATCH_DIR="${ROOT}/kernel/patches-4.9"
FRAGMENT="${ROOT}/kernel/targets/qemu-virt/qemu_virt_arm64_4.9.fragment"
CROSS_COMPILE="${ROOT}/.sources/gcc-linaro-7.5/bin/aarch64-linux-gnu-"
JOBS=2

export ARCH=arm64
export CROSS_COMPILE

if [[ ! -d "${WORK_SRC}" ]]; then
    echo "[build_qemu_kernel] Copying clean Linux 4.9.337 source to ${WORK_SRC}..."
    cp -a "${CLEAN_SRC}" "${WORK_SRC}"
fi

# Apply patches if not already applied
for p in "${PATCH_DIR}"/*.patch; do
    [[ -e "$p" ]] || continue
    pname="$(basename "$p")"
    if patch -d "${WORK_SRC}" -p1 -R --dry-run --silent < "$p" >/dev/null 2>&1; then
        echo "[build_qemu_kernel] Patch already applied: ${pname}"
    else
        echo "[build_qemu_kernel] Applying patch: ${pname}"
        patch -d "${WORK_SRC}" -p1 < "$p"
    fi
done

mkdir -p "${OUT_DIR}"

echo "[build_qemu_kernel] Generating base arm64 defconfig..."
make -C "${WORK_SRC}" O="${OUT_DIR}" -j"${JOBS}" defconfig

echo "[build_qemu_kernel] Merging BackDroid fragment ${FRAGMENT}..."
KCONFIG_CONFIG="${OUT_DIR}/.config" "${WORK_SRC}/scripts/kconfig/merge_config.sh" \
    -m -O "${OUT_DIR}" "${OUT_DIR}/.config" "${FRAGMENT}"

echo "[build_qemu_kernel] Running olddefconfig..."
make -C "${WORK_SRC}" O="${OUT_DIR}" -j"${JOBS}" olddefconfig

echo "[build_qemu_kernel] Verifying required config options..."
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
    CONFIG_ANDROID_LOW_MEMORY_KILLER
    CONFIG_CGROUPS
    CONFIG_CGROUP_CPUACCT
    CONFIG_CGROUP_SCHED
    CONFIG_RT_GROUP_SCHED
    CONFIG_CPUSETS
    CONFIG_CGROUP_FREEZER
    CONFIG_EXT4_FS
    CONFIG_EXT4_FS_SECURITY
    CONFIG_EXT4_FS_POSIX_ACL
    CONFIG_FUSE_FS
    CONFIG_TMPFS
    CONFIG_TMPFS_XATTR
    CONFIG_TMPFS_POSIX_ACL
    CONFIG_BLK_DEV_INITRD
    CONFIG_RD_GZIP
    CONFIG_BLK_DEV_LOOP
    CONFIG_DEVTMPFS
    CONFIG_SECURITY_SELINUX
    CONFIG_SECURITY_SELINUX_DEVELOP
    CONFIG_SECURITY_SELINUX_BOOTPARAM
    CONFIG_SECURITY_NETWORK
    CONFIG_DEFAULT_SECURITY_SELINUX
    CONFIG_DRM
    CONFIG_DRM_VIRTIO_GPU
    CONFIG_DRM_FBDEV_EMULATION
    CONFIG_FB
    CONFIG_VIRTIO_PCI
    CONFIG_VIRTIO_BLK
    CONFIG_VIRTIO_NET
    CONFIG_VIRTIO_INPUT
    CONFIG_VIRTIO_CONSOLE
    CONFIG_INPUT_EVDEV
    CONFIG_RTC_DRV_PL031
    CONFIG_SERIAL_AMBA_PL011
    CONFIG_SERIAL_AMBA_PL011_CONSOLE
    CONFIG_UNIX
    CONFIG_INET
    CONFIG_PACKET
    CONFIG_NET_KEY
    CONFIG_IP_ADVANCED_ROUTER
    CONFIG_NETFILTER
    CONFIG_NF_CONNTRACK
    CONFIG_TUN
    CONFIG_VFAT_FS
    CONFIG_FAT_FS
    CONFIG_NLS_CODEPAGE_437
    CONFIG_NLS_ISO8859_1
    CONFIG_NLS_UTF8
    CONFIG_SYSVIPC
    CONFIG_HIGH_RES_TIMERS
    CONFIG_NO_HZ
    CONFIG_PREEMPT
    CONFIG_IKCONFIG
    CONFIG_IKCONFIG_PROC
    CONFIG_MAGIC_SYSRQ
    CONFIG_PRINTK_TIME
)

MISSING=0
for opt in "${REQUIRED_Y[@]}"; do
    if ! grep -q "^${opt}=y$" "${OUT_DIR}/.config"; then
        echo "[ERROR] Missing ${opt}=y"
        MISSING=1
    fi
done

if grep -q "^CONFIG_DEVTMPFS_MOUNT=y$" "${OUT_DIR}/.config"; then
    echo "[ERROR] CONFIG_DEVTMPFS_MOUNT must be disabled!"
    MISSING=1
fi

if grep -q "^CONFIG_ANDROID_PARANOID_NETWORK=y$" "${OUT_DIR}/.config"; then
    echo "[ERROR] CONFIG_ANDROID_PARANOID_NETWORK must be disabled!"
    MISSING=1
fi

if [[ "${MISSING}" -ne 0 ]]; then
    exit 1
fi

echo "[build_qemu_kernel] All required options verified."
echo "[build_qemu_kernel] Building Image with -j${JOBS}..."
make -C "${WORK_SRC}" O="${OUT_DIR}" -j"${JOBS}" Image

echo "[build_qemu_kernel] Build complete: ${OUT_DIR}/arch/arm64/boot/Image"
cp -f "${OUT_DIR}/arch/arm64/boot/Image" "${OUT_DIR}/Image"
ls -lh "${OUT_DIR}/Image"
file "${OUT_DIR}/Image"
