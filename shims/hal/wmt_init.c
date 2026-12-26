/*
 * Copyright (C) 2026 BackDroid Contributors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * BackDroid native ARMv7 MT6765/MT6761 CONSYS WMT initializer (backdroid-wmt-init).
 * Replaces stock 64-bit /vendor/bin/wmt_loader + wmt_launcher with a minimal
 * 32-bit binary using the exact /dev/wmtdetect and /dev/stpwmt compat ioctls.
 */

#define LOG_TAG "wmt_backdroid"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cutils/log.h>
#include <cutils/properties.h>

/* /dev/wmtdetect ioctls (wmt_detect.h) */
#define WMT_DETECT_IOC_MAGIC          'w'
#define COMBO_IOCTL_SET_CHIP_ID       _IOW(WMT_DETECT_IOC_MAGIC, 1, int)
#define COMBO_IOCTL_GET_SOC_CHIP_ID   _IOR(WMT_DETECT_IOC_MAGIC, 3, int)
#define COMBO_IOCTL_DO_MODULE_INIT    _IOR(WMT_DETECT_IOC_MAGIC, 4, int)
#define COMBO_IOCTL_MODULE_CLEANUP    _IOR(WMT_DETECT_IOC_MAGIC, 5, int)

/* /dev/stpwmt ioctls (wmt_dev.c) */
#define WMT_IOC_MAGIC                 0xa0
#define WMT_IOCTL_SET_PATCH_NAME      _IOW(WMT_IOC_MAGIC, 4, char *)
#define WMT_IOCTL_SET_STP_MODE        _IOW(WMT_IOC_MAGIC, 5, int)
#define WMT_IOCTL_SET_LAUNCHER_KILL   _IOW(WMT_IOC_MAGIC, 13, int)
#define WMT_IOCTL_SET_PATCH_NUM       _IOW(WMT_IOC_MAGIC, 14, int)
#define WMT_IOCTL_SET_PATCH_INFO      _IOW(WMT_IOC_MAGIC, 15, char *)
#define WMT_IOCTL_WMT_CFG_NAME        _IOWR(WMT_IOC_MAGIC, 21, char *)
#define WMT_IOCTL_WMT_QUERY_CHIPID    _IOR(WMT_IOC_MAGIC, 22, int)
#define WMT_IOCTL_WMT_TELL_CHIPID     _IOW(WMT_IOC_MAGIC, 23, int)
#define WMT_IOCTL_SET_ROM_PATCH_INFO  _IOW(WMT_IOC_MAGIC, 31, char *)

#define WMTDRV_TYPE_BT                0
#define WMTDRV_TYPE_WIFI              3
#define WMTDRV_TYPE_WMT               4

#define STP_BTIF_FULL                 0x03
#define WMT_FM_COMM                   0x02
#define DEFAULT_STP_MODE              ((WMT_FM_COMM << 4) | STP_BTIF_FULL)

#define FW_DIR                        "/vendor_fw/firmware/"
#define WMT_CFG_NAME                  "WMT_SOC.cfg"
#define SOC_PATCH_NAME                "soc1_0_patch_mcu_1_1_hdr.bin"
#define SOC_PATCH_FULL_PATH           FW_DIR SOC_PATCH_NAME

#define WIFI_NVRAM_PATH               "/mnt/vendor/nvdata/APCFG/APRDEB/WIFI"
#define WIFI_NVRAM_REC_SIZE           2048
#define WIFI_NVRAM_PREFIX             "WR-BUF:NVRAM"
#define WIFI_NVRAM_PREF_LEN           12

struct wmt_patch_info {
    uint32_t dowloadSeq;
    uint8_t  addRess[4];
    uint8_t  patchName[256];
};

struct wmt_rom_patch_info {
    uint32_t type;
    uint8_t  addRess[4];
    uint8_t  patchName[256];
};

struct rom_patch_entry {
    uint32_t type;
    const char *name;
};

static const struct rom_patch_entry k_rom_patches[] = {
    { WMTDRV_TYPE_BT,   "soc1_0_ram_bt_1_1_hdr.bin"   },
    { WMTDRV_TYPE_WIFI, "soc1_0_ram_wifi_1_1_hdr.bin" },
    { WMTDRV_TYPE_WMT,  "soc1_0_ram_mcu_1_1_hdr.bin"  },
};

static volatile sig_atomic_t g_quit = 0;

static void handle_sig(int sig)
{
    (void)sig;
    g_quit = 1;
}

static int wait_and_open(const char *path, int flags, int timeout_secs)
{
    int elapsed_ms = 0;
    while (elapsed_ms < timeout_secs * 1000 && !g_quit) {
        int fd = open(path, flags);
        if (fd >= 0) return fd;
        usleep(200 * 1000);
        elapsed_ms += 200;
    }
    return -1;
}

static int read_patch_info(const char *full_path, uint8_t addr_out[4])
{
    int fd = open(full_path, O_RDONLY);
    if (fd < 0) {
        ALOGE("Failed to open patch %s: %s", full_path, strerror(errno));
        return -1;
    }
    uint8_t hdr[32];
    ssize_t n = read(fd, hdr, sizeof(hdr));
    close(fd);
    if (n < 28) {
        ALOGE("Short patch header read (%zd) from %s", n, full_path);
        return -1;
    }
    memcpy(addr_out, hdr + 24, 4);
    addr_out[0] = 0; /* byte 24 (0x11) is a header tag; stock wmt_launcher zeros addRess[0] */
    ALOGI("Patch %s header addr=%02x:%02x:%02x:%02x hw=%02x%02x sw=%02x%02x",
          full_path, addr_out[0], addr_out[1], addr_out[2], addr_out[3],
          hdr[20], hdr[21], hdr[22], hdr[23]);
    return 0;
}

static int register_mcu_patch(int wmt_fd, int *patch_set)
{
    if (*patch_set) {
        return 0;
    }
    struct wmt_patch_info pinfo;
    memset(&pinfo, 0, sizeof(pinfo));
    if (read_patch_info(SOC_PATCH_FULL_PATH, pinfo.addRess) != 0) {
        ALOGW("Continuing without patch info (%s unreadable)", SOC_PATCH_FULL_PATH);
        return -1;
    }
    pinfo.dowloadSeq = 1;
    snprintf((char *)pinfo.patchName, sizeof(pinfo.patchName), "%s", SOC_PATCH_NAME);
    if (ioctl(wmt_fd, WMT_IOCTL_SET_PATCH_NUM, 1UL) < 0) {
        ALOGW("WMT_IOCTL_SET_PATCH_NUM(1) failed: %s", strerror(errno));
    }
    if (ioctl(wmt_fd, WMT_IOCTL_SET_PATCH_INFO, &pinfo) < 0) {
        ALOGW("WMT_IOCTL_SET_PATCH_INFO(%s) failed: %s", pinfo.patchName, strerror(errno));
        return -1;
    }
    *patch_set = 1;
    return 0;
}

static void register_rom_patches(int wmt_fd)
{
    for (size_t i = 0; i < sizeof(k_rom_patches) / sizeof(k_rom_patches[0]); i++) {
        char full_path[512];
        snprintf(full_path, sizeof(full_path), "%s%s", FW_DIR, k_rom_patches[i].name);
        if (access(full_path, R_OK) != 0) {
            ALOGW("ROM patch %s not readable, skipping", full_path);
            continue;
        }
        struct wmt_rom_patch_info rinfo;
        memset(&rinfo, 0, sizeof(rinfo));
        if (read_patch_info(full_path, rinfo.addRess) != 0) {
            continue;
        }
        rinfo.type = k_rom_patches[i].type;
        snprintf((char *)rinfo.patchName, sizeof(rinfo.patchName), "%s", k_rom_patches[i].name);
        if (ioctl(wmt_fd, WMT_IOCTL_SET_ROM_PATCH_INFO, &rinfo) < 0) {
            ALOGW("WMT_IOCTL_SET_ROM_PATCH_INFO(type=%u, %s) failed: %s",
                  rinfo.type, rinfo.patchName, strerror(errno));
        } else {
            ALOGI("Registered ROM patch type=%u name=%s", rinfo.type, rinfo.patchName);
        }
    }
}

static void load_wifi_nvram(void)
{
    int waited = 0;
    while (waited < 50 && !g_quit) {
        if (access(WIFI_NVRAM_PATH, R_OK) == 0 && access("/dev/wmtWifi", W_OK) == 0) {
            break;
        }
        usleep(100 * 1000);
        waited++;
    }
    if (access(WIFI_NVRAM_PATH, R_OK) != 0) {
        ALOGW("Wi-Fi NVRAM %s not readable after %d ms", WIFI_NVRAM_PATH, waited * 100);
        return;
    }
    if (access("/dev/wmtWifi", W_OK) != 0) {
        ALOGW("/dev/wmtWifi not writable after %d ms", waited * 100);
        return;
    }

    int nfd = open(WIFI_NVRAM_PATH, O_RDONLY);
    if (nfd < 0) {
        ALOGW("Failed to open %s: %s", WIFI_NVRAM_PATH, strerror(errno));
        return;
    }

    uint8_t buf[WIFI_NVRAM_PREF_LEN + WIFI_NVRAM_REC_SIZE];
    memcpy(buf, WIFI_NVRAM_PREFIX, WIFI_NVRAM_PREF_LEN);
    size_t total = 0;
    while (total < WIFI_NVRAM_REC_SIZE) {
        ssize_t n = read(nfd, buf + WIFI_NVRAM_PREF_LEN + total, WIFI_NVRAM_REC_SIZE - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            ALOGW("read(%s) failed: %s", WIFI_NVRAM_PATH, strerror(errno));
            close(nfd);
            return;
        }
        if (n == 0) break;
        total += (size_t)n;
    }
    close(nfd);

    if (total != WIFI_NVRAM_REC_SIZE) {
        ALOGW("Short Wi-Fi NVRAM read: %zu/%d bytes from %s",
              total, WIFI_NVRAM_REC_SIZE, WIFI_NVRAM_PATH);
        return;
    }

    const uint8_t *mac = buf + WIFI_NVRAM_PREF_LEN + 4;
    ALOGI("Loaded %zuB Wi-Fi NVRAM from %s (MAC %02x:%02x:%02x:%02x:%02x:%02x)",
          total, WIFI_NVRAM_PATH,
          mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    int wfd = open("/dev/wmtWifi", O_WRONLY);
    if (wfd < 0) {
        ALOGW("Failed to open /dev/wmtWifi for NVRAM write: %s", strerror(errno));
        return;
    }

    ssize_t written = -1;
    for (int attempt = 0; attempt < 3 && !g_quit; attempt++) {
        written = write(wfd, buf, sizeof(buf));
        if (written == (ssize_t)sizeof(buf)) {
            ALOGI("Wrote %zdB WR-BUF:NVRAM to /dev/wmtWifi (attempt %d)", written, attempt + 1);
            close(wfd);
            return;
        }
        int err = errno;
        ALOGW("write(/dev/wmtWifi, WR-BUF:NVRAM) attempt %d returned %zd (errno=%d: %s)",
              attempt + 1, written, err, strerror(err));
        if (err != ENOTSUP && err != EOPNOTSUPP && err != EAGAIN) {
            break;
        }
        usleep(200 * 1000);
    }
    close(wfd);
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);

    /* 1. Wait for /dev/wmtdetect, detect SoC chip ID, and run built-in module init. */
    int detect_fd = wait_and_open("/dev/wmtdetect", O_RDWR, 15);
    if (detect_fd < 0) {
        ALOGE("Timed out waiting for /dev/wmtdetect");
        return 1;
    }

    int chip_id = 0;
    for (int retry = 0; retry < 10 && chip_id <= 0 && !g_quit; retry++) {
        chip_id = ioctl(detect_fd, COMBO_IOCTL_GET_SOC_CHIP_ID, 0);
        if (chip_id <= 0) {
            usleep(200 * 1000);
        }
    }
    if (chip_id <= 0) {
        chip_id = 0x6765;
        ALOGW("COMBO_IOCTL_GET_SOC_CHIP_ID returned %d, defaulting to 0x%x", chip_id, chip_id);
    } else {
        ALOGI("Detected CONSYS SoC chip ID: 0x%04x", chip_id);
    }

    char chip_str[16];
    snprintf(chip_str, sizeof(chip_str), "0x%x", chip_id);
    property_set("persist.vendor.connsys.chipid", chip_str);

    if (ioctl(detect_fd, COMBO_IOCTL_SET_CHIP_ID, (unsigned long)chip_id) < 0) {
        ALOGW("COMBO_IOCTL_SET_CHIP_ID(0x%x) failed: %s", chip_id, strerror(errno));
    }

    int cleanup_ret = ioctl(detect_fd, COMBO_IOCTL_MODULE_CLEANUP, 0UL);
    ALOGI("COMBO_IOCTL_MODULE_CLEANUP -> %d", cleanup_ret);

    int init_ret = ioctl(detect_fd, COMBO_IOCTL_DO_MODULE_INIT, (unsigned long)chip_id);
    ALOGI("COMBO_IOCTL_DO_MODULE_INIT(0x%x) -> %d", chip_id, init_ret);
    close(detect_fd);

    /* 2. Wait for /dev/stpwmt and configure patch path, WMT_SOC.cfg, and BTIF STP mode. */
    int wmt_fd = wait_and_open("/dev/stpwmt", O_RDWR, 15);
    if (wmt_fd < 0) {
        ALOGE("Timed out waiting for /dev/stpwmt");
        return 2;
    }

    int wmt_chip = ioctl(wmt_fd, WMT_IOCTL_WMT_QUERY_CHIPID, 0);
    ALOGI("WMT_IOCTL_WMT_QUERY_CHIPID -> 0x%04x", wmt_chip);
    if (wmt_chip <= 0) wmt_chip = chip_id;
    if (ioctl(wmt_fd, WMT_IOCTL_WMT_TELL_CHIPID, (unsigned long)wmt_chip) < 0) {
        ALOGW("WMT_IOCTL_WMT_TELL_CHIPID(0x%x) failed: %s", wmt_chip, strerror(errno));
    }

    char patch_dir[256];
    memset(patch_dir, 0, sizeof(patch_dir));
    snprintf(patch_dir, sizeof(patch_dir), "%s", FW_DIR);
    if (ioctl(wmt_fd, WMT_IOCTL_SET_PATCH_NAME, patch_dir) < 0) {
        ALOGW("WMT_IOCTL_SET_PATCH_NAME(%s) failed: %s", patch_dir, strerror(errno));
    }

    char cfg_name[256];
    memset(cfg_name, 0, sizeof(cfg_name));
    snprintf(cfg_name, sizeof(cfg_name), "%s", WMT_CFG_NAME);
    if (ioctl(wmt_fd, WMT_IOCTL_WMT_CFG_NAME, cfg_name) < 0) {
        ALOGW("WMT_IOCTL_WMT_CFG_NAME(%s) failed: %s", cfg_name, strerror(errno));
    }

    /* Wait briefly for read-only /vendor mount before reading patch header. */
    int vendor_wait = 0;
    while (access(SOC_PATCH_FULL_PATH, R_OK) != 0 && vendor_wait < 50 && !g_quit) {
        usleep(100 * 1000);
        vendor_wait++;
    }

    int patch_set = 0;
    register_mcu_patch(wmt_fd, &patch_set);
    register_rom_patches(wmt_fd);

    int stp_ret = ioctl(wmt_fd, WMT_IOCTL_SET_STP_MODE, (unsigned long)DEFAULT_STP_MODE);
    ALOGI("WMT_IOCTL_SET_STP_MODE(0x%x) -> %d", DEFAULT_STP_MODE, stp_ret);
    if (ioctl(wmt_fd, WMT_IOCTL_SET_LAUNCHER_KILL, 0UL) < 0) {
        ALOGW("WMT_IOCTL_SET_LAUNCHER_KILL(0) failed: %s", strerror(errno));
    }

    load_wifi_nvram();

    property_set("vendor.connsys.driver.ready", "yes");
    ALOGI("BackDroid CONSYS WMT ready (chip=0x%04x, stp=0x%x); entering ul_cmd poll loop",
          wmt_chip, DEFAULT_STP_MODE);

    struct pollfd pfd;
    pfd.fd = wmt_fd;
    pfd.events = POLLIN;
    while (!g_quit) {
        pfd.revents = 0;
        int pr = poll(&pfd, 1, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            ALOGE("poll(/dev/stpwmt) failed: %s", strerror(errno));
            break;
        }
        if (pfd.revents & POLLIN) {
            char cmd[256];
            ssize_t n = read(wmt_fd, cmd, sizeof(cmd) - 1);
            if (n < 0) {
                if (errno == EINTR) continue;
                ALOGW("read(/dev/stpwmt) failed: %s", strerror(errno));
                continue;
            }
            cmd[n] = '\0';
            ALOGI("stpwmt ul_cmd: '%s'", cmd);
            if (strcmp(cmd, "srh_patch") == 0) {
                register_mcu_patch(wmt_fd, &patch_set);
            } else if (strcmp(cmd, "srh_rom_patch") == 0) {
                register_rom_patches(wmt_fd);
            }
            if (write(wmt_fd, "ok", 2) < 0) {
                ALOGW("write(/dev/stpwmt, \"ok\") failed: %s", strerror(errno));
            }
        }
    }

    ioctl(wmt_fd, WMT_IOCTL_SET_LAUNCHER_KILL, 1UL);
    close(wmt_fd);
    return 0;
}
