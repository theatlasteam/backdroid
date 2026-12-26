#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NDK="${ROOT}/.sources/android-ndk-r19c"
BIN="${NDK}/toolchains/llvm/prebuilt/linux-x86_64/bin"
CC="${BIN}/armv7a-linux-androideabi19-clang"
AR="${BIN}/arm-linux-androideabi-ar"
CORE_INC="${ROOT}/.sources/aosp-kitkat-core/include"
SYSLIBS="${ROOT}/build/shims/syslibs-api19"
NL_SRC="${ROOT}/.sources/libnl-tiny"
WPA_SRC="${ROOT}/.sources/aosp-kitkat-wpa_supplicant_8/wpa_supplicant"
BDIR="${ROOT}/build/wpa-obj-api19"
OUTDIR="${ROOT}/build/shims/api19/bin"
JOBS=2

mkdir -p "${BDIR}/nl" "${OUTDIR}"

# Recognize NDK UAPI netlink.h include guard inside libnl-tiny's netlink-kernel.h
sed -i 's/^#ifndef __LINUX_NETLINK_H$/#if !defined(__LINUX_NETLINK_H) \&\& !defined(_UAPI__LINUX_NETLINK_H)/' \
    "${NL_SRC}/include/netlink/netlink-kernel.h"

echo "=== 1. Building libnl-tiny.a (ARMv7 API 19) ==="
NL_FILES=(
    attr.c cache.c cache_mngt.c error.c genl.c genl_ctrl.c
    genl_family.c genl_mngt.c handlers.c msg.c nl.c object.c
    socket.c unl.c
)
NL_OBJS=()
for f in "${NL_FILES[@]}"; do
    obj="${BDIR}/nl/${f%.c}.o"
    "${CC}" -march=armv7-a -mfloat-abi=softfp -mfpu=neon -marm -fPIE -O2 \
        -D__ANDROID_API__=19 -D_GNU_SOURCE \
        -include linux/netlink.h -D__LINUX_NETLINK_H \
        -Wno-unused-parameter -Wno-sign-compare -Wno-pointer-sign \
        -I"${NL_SRC}/include" \
        -c "${NL_SRC}/${f}" -o "${obj}"
    NL_OBJS+=("${obj}")
done
rm -f "${BDIR}/libnl-tiny.a"
"${AR}" rcs "${BDIR}/libnl-tiny.a" "${NL_OBJS[@]}"

echo "=== 2. Configuring AOSP KitKat wpa_supplicant (nl80211 + internal TLS) ==="
cat > "${WPA_SRC}/.config" <<'EOF'
CONFIG_DRIVER_NL80211=y
CONFIG_LIBNL20=y
CONFIG_LIBNL_TINY=y
CONFIG_CTRL_IFACE=y
CONFIG_CTRL_IFACE_UNIX=y
CONFIG_BACKEND=file
CONFIG_OS=unix
CONFIG_ANDROID_LOG=y
CONFIG_TLS=internal
CONFIG_INTERNAL_LIBTOMMATH=y
CONFIG_IEEE80211N=y
CONFIG_NO_ROAMING=y
CONFIG_DEBUG_FILE=y
EOF

cat > "${BDIR}/driver_cmd.c" <<'EOF'
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

int wpa_driver_nl80211_driver_cmd(void *priv, char *cmd, char *buf, size_t buf_len)
{
    (void)priv;
    if (!cmd) return -1;
    if (strncasecmp(cmd, "MACADDR", 7) == 0) {
        if (!buf || buf_len < 32) return -1;
        FILE *f = fopen("/sys/class/net/wlan0/address", "r");
        if (!f) return -1;
        char mac[32] = {0};
        if (!fgets(mac, sizeof(mac), f)) {
            fclose(f);
            return -1;
        }
        fclose(f);
        size_t len = strlen(mac);
        while (len > 0 && (mac[len - 1] == '\n' || mac[len - 1] == '\r')) {
            mac[--len] = '\0';
        }
        return snprintf(buf, buf_len, "Macaddr = %s\n", mac);
    }
    if (strncasecmp(cmd, "STOP", 4) == 0 ||
        strncasecmp(cmd, "START", 5) == 0 ||
        strncasecmp(cmd, "SCAN-ACTIVE", 11) == 0 ||
        strncasecmp(cmd, "SCAN-PASSIVE", 12) == 0 ||
        strncasecmp(cmd, "RXFILTER-", 9) == 0 ||
        strncasecmp(cmd, "BTCOEX", 6) == 0 ||
        strncasecmp(cmd, "SETSUSPENDMODE", 14) == 0 ||
        strncasecmp(cmd, "POWERMODE", 9) == 0 ||
        strncasecmp(cmd, "COUNTRY", 7) == 0 ||
        strncasecmp(cmd, "SETBAND", 7) == 0 ||
        strncasecmp(cmd, "BGSCAN-", 7) == 0 ||
        strncasecmp(cmd, "MIRACAST", 8) == 0 ||
        strncasecmp(cmd, "SETSUSPENDOPT", 13) == 0) {
        if (buf && buf_len > 0) buf[0] = '\0';
        return 0;
    }
    return -1;
}

int p2p_set_country(void *p2p, const char *country)
{
    (void)p2p;
    (void)country;
    return 0;
}
EOF
"${CC}" -march=armv7-a -mfloat-abi=softfp -mfpu=neon -marm -fPIE -O2 \
    -D__ANDROID_API__=19 -c "${BDIR}/driver_cmd.c" -o "${BDIR}/driver_cmd.o"

EXTRA_CFLAGS=(
    -march=armv7-a -mfloat-abi=softfp -mfpu=neon -marm -fPIE -O2
    -D__ANDROID_API__=19
    -DANDROID
    -DCONFIG_ANDROID_LOG
    -DHAVE_ANDROID_OS=1
    -DWPA_IGNORE_CONFIG_ERRORS
    -DCONFIG_CTRL_IFACE_CLIENT_DIR=\"/data/misc/wifi/sockets\"
    -DCONFIG_CTRL_IFACE_DIR=\"/data/system/wpa_supplicant\"
    -DCONFIG_LIBNL20
    -D_GNU_SOURCE
    -D__inline__=inline
    -Wno-error
    -I"${NL_SRC}/include"
    -isystem "${CORE_INC}"
    -I"${ROOT}/.sources/aosp-kitkat-wpa_supplicant_8/src/drivers"
)

echo "=== 3. Building wpa_supplicant (-j${JOBS}) ==="
make -C "${WPA_SRC}" clean >/dev/null 2>&1 || true
CFLAGS="${EXTRA_CFLAGS[*]}" \
make -C "${WPA_SRC}" -j"${JOBS}" \
    CC="${CC}" \
    AR="${AR}" \
    LDFLAGS="-march=armv7-a -mfloat-abi=softfp -mfpu=neon -pie -Wl,--hash-style=both -L${SYSLIBS}" \
    LIBS="${BDIR}/driver_cmd.o ${BDIR}/libnl-tiny.a -lcutils -llog -lm -ldl -lc" \
    LIBS_c="-lcutils -llog -lc" \
    LIBS_p="-lcutils -llog -lc" \
    wpa_supplicant

cp -f "${WPA_SRC}/wpa_supplicant" "${OUTDIR}/wpa_supplicant"
chmod 0755 "${OUTDIR}/wpa_supplicant"
ls -lh "${OUTDIR}/wpa_supplicant"
file "${OUTDIR}/wpa_supplicant"
