/*
 * BackDroid MT6761/MT6765 ECCCI modem bring-up, read-only-safe FS overlay,
 * and minimal RPC daemon (/system/bin/ccci_mdinit).
 *
 * MIT License — Copyright (c) 2026 BackDroid Contributors.
 *
 * Factory partitions (/mnt/vendor/{nvdata,nvcfg,protect_f,protect_s}) are
 * mounted strictly read-only. All modem writes/creates/deletes/renames go
 * exclusively to /data/nvram_overlay/.
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/types.h>
#include <termios.h>
#include <unistd.h>

#include <android/log.h>
#include <cutils/properties.h>

#define LOG_TAG "ccci_backdroid"
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN,  LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

/* Exact values from drivers/misc/mediatek/eccci/mt6765/ccci_config.h & inc/ccci_core.h */
#define CCCI_MTU          (3584 - 128) /* 3456 bytes */
#define CCCI_FS_RX        14
#define CCCI_FS_TX        15
#define CCCI_RPC_RX       32
#define CCCI_RPC_TX       33

#define CCCI_IOC_MAGIC    'C'
#define CCCI_IOC_GET_MD_STATE     _IOR(CCCI_IOC_MAGIC, 1, unsigned int)
#define CCCI_IOC_DO_START_MD      _IO(CCCI_IOC_MAGIC, 13)
#define CCCI_IOC_SET_BOOT_DATA    _IOW(CCCI_IOC_MAGIC, 47, unsigned int[16])
#define CCCI_IOC_SET_MD_BOOT_MODE _IOW(CCCI_IOC_MAGIC, 58, unsigned int)

struct ccci_ccb_config {
    unsigned int user_id;
    unsigned char core_id;
    unsigned int dl_page_size;
    unsigned int ul_page_size;
    unsigned int dl_buff_size;
    unsigned int ul_buff_size;
};

struct ccb_ctrl_info {
    unsigned int user_id;
    unsigned int ctrl_offset;
    unsigned int ctrl_addr;
    unsigned int ctrl_length;
};

#define CCCI_IOC_GET_CCB_CONFIG_LENGTH _IOR(CCCI_IOC_MAGIC, 63, unsigned int)
#define CCCI_IOC_GET_CCB_CONFIG        _IOWR(CCCI_IOC_MAGIC, 64, struct ccci_ccb_config)
#define CCCI_IOC_CCB_CTRL_INFO         _IOWR(CCCI_IOC_MAGIC, 71, struct ccb_ctrl_info)
#define CCB_MAGIC_GUARD                0xeeff0011U

#define MD_BOOT_MODE_NORMAL 1
#define MD_DBG_DUMP_INVALID 0xFFFFFFFFU

#define FS_MAX_SLOTS      5
#define FS_BUF_SIZE       32768
#define FS_MAX_ARGS       6
#define FS_MAX_HANDLES    64
#define FS_MAX_FINDS      32

#define FS_PACKET_MORE_BIT 0x80000000U
#define FS_OP_REPLY_MASK   0xFFFF0000U

/* MediaTek Nucleus FS error codes (negative values) */
#define FS_NO_ERROR             0
#define FS_ERROR_RESERVED      (-1)
#define FS_PARAM_ERROR         (-2)
#define FS_INVALID_FILENAME    (-3)
#define FS_FILE_NOT_FOUND      (-9)
#define FS_PATH_NOT_FOUND      (-19)
#define FS_INVALID_FILE_HANDLE (-38)
#define FS_TOO_MANY_FILES      (-44)
#define FS_NO_MORE_FILES       (-18)
#define FS_FILE_EXISTS         (-36)

/* MediaTek Nucleus FS open flags */
#define MTK_FS_READ_ONLY        0x00000100U
#define MTK_FS_CREATE           0x00010000U
#define MTK_FS_CREATE_ALWAYS    0x00020000U
#define MTK_FS_OPEN_SHARED      0x00000200U

/* MediaTek FS opcodes */
enum {
    FS_OP_OPEN          = 0x1001,
    FS_OP_SEEK          = 0x1002,
    FS_OP_READ          = 0x1003,
    FS_OP_WRITE         = 0x1004,
    FS_OP_CLOSE         = 0x1005,
    FS_OP_CLOSEALL      = 0x1006,
    FS_OP_CREATEDIR     = 0x1007,
    FS_OP_REMOVEDIR     = 0x1008,
    FS_OP_GETFILESIZE   = 0x1009,
    FS_OP_GETFOLDERSIZE = 0x100A,
    FS_OP_RENAME        = 0x100B,
    FS_OP_MOVE          = 0x100C,
    FS_OP_COUNT         = 0x100D,
    FS_OP_GETDISKINFO   = 0x100E,
    FS_OP_DELETE        = 0x100F,
    FS_OP_GETATTRIBUTES = 0x1010,
    FS_OP_OPENHINT      = 0x1011,
    FS_OP_FINDFIRST     = 0x1012,
    FS_OP_FINDNEXT      = 0x1013,
    FS_OP_FINDCLOSE     = 0x1014,
    FS_OP_LOCKFAT       = 0x1015,
    FS_OP_UNLOCKALL     = 0x1016,
    FS_OP_SHUTDOWN      = 0x1017,
    FS_OP_XDELETE       = 0x1018,
    FS_OP_CLEARDISKFLAG = 0x1019,
    FS_OP_GETDRIVE      = 0x101A,
    FS_OP_GETCLUSTERSIZE= 0x101B,
    FS_OP_SETDISKFLAG   = 0x101C,
    FS_OP_RESTORE       = 0x1021,
    FS_OP_CMPT_READ     = 0x1022,
    FS_OP_GET_FILE_DETAIL = 0x1023,
    FS_OP_CMPT_WRITE    = 0x1024,
    FS_OP_BIN_REGION_ACCESS = 0x1025,
};

#define IPC_RPC_QUERY_AP_SYS_PROPERTY 0x400FU

struct ccci_header {
    uint32_t data[2];
    uint32_t channel;
    uint32_t reserved;
} __attribute__((packed));

struct tlv_arg {
    uint32_t len;
    const uint8_t *ptr;
};

struct out_arg {
    uint32_t len;
    const void *ptr;
};

struct fs_slot {
    uint8_t buf[FS_BUF_SIZE];
    uint32_t len;
    uint32_t active;
};

struct fs_handle {
    int fd;
    int used;
    int writable;
    char rel[512];
};

struct find_handle {
    DIR *dir;
    int used;
    char dir_path[512];
    char pattern[128];
};

static struct fs_slot g_fs_slots[FS_MAX_SLOTS];
static struct fs_handle g_handles[FS_MAX_HANDLES];
static struct find_handle g_finds[FS_MAX_FINDS];
static pthread_mutex_t g_fs_lock = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t align4(uint32_t n) {
    return (n + 3U) & ~3U;
}

static inline uint32_t rd_u32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline void wr_u32(uint8_t *p, uint32_t v) {
    memcpy(p, &v, 4);
}

static int parse_tlvs(const uint8_t *payload, uint32_t payload_len,
                      uint32_t *op_id_out, uint32_t *argc_out,
                      struct tlv_arg args[FS_MAX_ARGS]) {
    if (payload_len < 8) return -1;
    uint32_t op_id = rd_u32(payload);
    uint32_t argc = rd_u32(payload + 4);
    if (argc > FS_MAX_ARGS) return -1;

    uint32_t off = 8;
    for (uint32_t i = 0; i < argc; i++) {
        if (off + 4 > payload_len) return -1;
        uint32_t len = rd_u32(payload + off);
        off += 4;
        uint32_t alen = align4(len);
        if (off + alen > payload_len) return -1;
        args[i].len = len;
        args[i].ptr = payload + off;
        off += alen;
    }
    *op_id_out = op_id;
    *argc_out = argc;
    return 0;
}

static int send_ccci_stream(int fd, uint16_t tx_ch, uint32_t slot,
                            uint32_t op_id, uint32_t argc,
                            const struct out_arg *args) {
    static uint8_t stream[FS_BUF_SIZE];
    uint32_t off = 0;
    uint32_t reply_op = op_id | FS_OP_REPLY_MASK;

    wr_u32(stream + off, argc);
    off += 4;

    for (uint32_t i = 0; i < argc; i++) {
        uint32_t len = args[i].len;
        uint32_t alen = align4(len);
        if (off + 4 + alen > sizeof(stream)) {
            ALOGE("reply overflow op=0x%x off=%u len=%u", op_id, off, len);
            return -1;
        }
        wr_u32(stream + off, len);
        off += 4;
        if (len > 0 && args[i].ptr) {
            memcpy(stream + off, args[i].ptr, len);
        }
        if (alen > len) {
            memset(stream + off + len, 0, alen - len);
        }
        off += alen;
    }

    uint32_t sent = 0;
    uint8_t pkt[sizeof(struct ccci_header) + 4 + CCCI_MTU];
    do {
        uint32_t rem = off - sent;
        uint32_t chunk = (rem > CCCI_MTU) ? CCCI_MTU : rem;
        int more = (sent + chunk < off) ? 1 : 0;

        struct ccci_header hdr;
        hdr.data[0] = more ? FS_PACKET_MORE_BIT : 0U;
        hdr.data[1] = (uint32_t)sizeof(hdr) + 4U + chunk;
        hdr.channel = tx_ch;
        hdr.reserved = slot;

        memcpy(pkt, &hdr, sizeof(hdr));
        wr_u32(pkt + sizeof(hdr), reply_op);
        if (chunk > 0) {
            memcpy(pkt + sizeof(hdr) + 4, stream + sent, chunk);
        }
        ssize_t total = (ssize_t)sizeof(hdr) + 4 + (ssize_t)chunk;
        ssize_t w;
        do {
            w = write(fd, pkt, (size_t)total);
        } while (w < 0 && errno == EINTR);
        if (w != total) {
            ALOGE("write ch=%u slot=%u op=0x%x ret=%zd/%zd errno=%d (%s)",
                  tx_ch, slot, op_id, w, total, errno, strerror(errno));
            return -1;
        }
        sent += chunk;
    } while (sent < off);

    return 0;
}

static int utf16_to_ascii(const uint8_t *src, uint32_t src_len,
                          char *dst, size_t dst_sz) {
    if (!src || dst_sz < 2) return -1;
    size_t out = 0;
    for (uint32_t i = 0; i + 1 < src_len && out + 1 < dst_sz; i += 2) {
        uint8_t lo = src[i];
        uint8_t hi = src[i + 1];
        if (lo == 0 && hi == 0) break;
        if (lo == '\\') lo = '/';
        dst[out++] = (hi == 0) ? (char)lo : '_';
        if (out >= 2 && dst[out - 2] == '.' && dst[out - 1] == '.') {
            return -1; /* reject path traversal */
        }
    }
    dst[out] = '\0';
    return (int)out;
}

static int ascii_to_utf16(const char *src, uint8_t *dst, size_t dst_sz) {
    size_t n = 0;
    while (src && *src && (n + 2) < dst_sz) {
        dst[n++] = (uint8_t)*src++;
        dst[n++] = 0;
    }
    if (n + 2 <= dst_sz) {
        dst[n++] = 0;
        dst[n++] = 0;
    }
    return (int)n;
}

/* Map modem drive prefix (Z:, X:, Y:) to relative path under nvdata/protect_f/protect_s. */
static int map_modem_path(const char *ascii, char *rel_out, size_t rel_sz) {
    if (!ascii || strlen(ascii) < 2 || ascii[1] != ':') return -1;
    char drv = (char)toupper((unsigned char)ascii[0]);
    const char *base = NULL;
    if (drv == 'Z')      base = "nvdata/md";
    else if (drv == 'X') base = "protect_f/md";
    else if (drv == 'Y') base = "protect_s/md";
    else return -1;

    const char *rest = ascii + 2;
    while (*rest == '/') rest++;
    if (*rest == '\0') {
        snprintf(rel_out, rel_sz, "%s", base);
    } else {
        snprintf(rel_out, rel_sz, "%s/%s", base, rest);
    }
    return 0;
}

static void resolve_read_path(const char *rel, char *out, size_t out_sz) {
    snprintf(out, out_sz, "/data/nvram_overlay/%s", rel);
    if (access(out, F_OK) == 0) return;
    snprintf(out, out_sz, "/mnt/vendor/%s", rel);
}

static void resolve_write_path(const char *rel, char *out, size_t out_sz) {
    snprintf(out, out_sz, "/data/nvram_overlay/%s", rel);
}

static int mkdir_p(const char *path, mode_t mode) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) < 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) < 0 && errno != EEXIST) return -1;
    return 0;
}

static int ensure_parent_dir(const char *full_path) {
    char parent[512];
    snprintf(parent, sizeof(parent), "%s", full_path);
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent) return 0;
    *slash = '\0';
    return mkdir_p(parent, 0770);
}

static int copy_to_overlay_if_needed(const char *rel, char *ov_path, size_t ov_sz) {
    resolve_write_path(rel, ov_path, ov_sz);
    if (access(ov_path, F_OK) == 0) return 0;

    char ro_path[512];
    snprintf(ro_path, sizeof(ro_path), "/mnt/vendor/%s", rel);
    int src = open(ro_path, O_RDONLY);
    if (src < 0) return -1;

    if (ensure_parent_dir(ov_path) < 0) {
        close(src);
        return -1;
    }
    int dst = open(ov_path, O_WRONLY | O_CREAT | O_TRUNC, 0660);
    if (dst < 0) {
        close(src);
        return -1;
    }
    uint8_t buf[4096];
    ssize_t n;
    while ((n = read(src, buf, sizeof(buf))) > 0) {
        ssize_t w = 0;
        while (w < n) {
            ssize_t r = write(dst, buf + w, (size_t)(n - w));
            if (r < 0) {
                if (errno == EINTR) continue;
                close(src);
                close(dst);
                return -1;
            }
            w += r;
        }
    }
    close(src);
    close(dst);
    return (n < 0) ? -1 : 0;
}

static int alloc_handle(int fd, int writable, const char *rel) {
    for (int i = 1; i < FS_MAX_HANDLES; i++) {
        if (!g_handles[i].used) {
            g_handles[i].used = 1;
            g_handles[i].fd = fd;
            g_handles[i].writable = writable;
            snprintf(g_handles[i].rel, sizeof(g_handles[i].rel), "%s", rel ? rel : "");
            return i;
        }
    }
    return -1;
}

static int do_fs_open(const char *rel, uint32_t flags) {
    int want_ro = (flags & MTK_FS_READ_ONLY) != 0;
    int want_create = (flags & (MTK_FS_CREATE | MTK_FS_CREATE_ALWAYS)) != 0;
    int want_trunc = (flags & MTK_FS_CREATE_ALWAYS) != 0;
    char path[512];
    int fd = -1;

    if (want_ro && !want_create) {
        resolve_read_path(rel, path, sizeof(path));
        fd = open(path, O_RDONLY);
    } else {
        if (!want_trunc) {
            copy_to_overlay_if_needed(rel, path, sizeof(path));
        } else {
            resolve_write_path(rel, path, sizeof(path));
        }
        ensure_parent_dir(path);
        int oflags = O_RDWR;
        if (want_create) oflags |= O_CREAT;
        if (want_trunc)  oflags |= O_TRUNC;
        fd = open(path, oflags, 0660);
    }

    if (fd < 0) {
        return (errno == ENOENT) ? FS_FILE_NOT_FOUND : FS_PATH_NOT_FOUND;
    }
    int h = alloc_handle(fd, !want_ro || want_create, rel);
    if (h < 0) {
        close(fd);
        return FS_TOO_MANY_FILES;
    }
    return h;
}

static int glob_match_ci(const char *pat, const char *str) {
    while (*pat && *str) {
        if (*pat == '*') {
            while (*pat == '*') pat++;
            if (*pat == '\0') return 1;
            while (*str) {
                if (glob_match_ci(pat, str)) return 1;
                str++;
            }
            return glob_match_ci(pat, str);
        } else if (*pat == '?' ||
                   tolower((unsigned char)*pat) == tolower((unsigned char)*str)) {
            pat++;
            str++;
        } else {
            return 0;
        }
    }
    while (*pat == '*') pat++;
    return (*pat == '\0' && *str == '\0');
}

static int pattern_match_simple(const char *name, const char *pat) {
    if (!pat || pat[0] == '\0' || strcmp(pat, "*") == 0 || strcmp(pat, "*.*") == 0) {
        return 1;
    }
    return glob_match_ci(pat, name);
}

static void handle_fs_request(int ccci_fd, uint32_t slot,
                              const uint8_t *payload, uint32_t payload_len) {
    uint32_t op_id = 0, argc = 0;
    struct tlv_arg args[FS_MAX_ARGS];
    memset(args, 0, sizeof(args));

    if (parse_tlvs(payload, payload_len, &op_id, &argc, args) < 0) {
        ALOGW("FS malformed packet slot=%u len=%u op=0x%x argc=%u",
              slot, payload_len,
              payload_len >= 4 ? rd_u32(payload) : 0,
              payload_len >= 8 ? rd_u32(payload + 4) : 0);
        return;
    }

    ALOGI("FS REQ slot=%u op=0x%x argc=%u len0=%u len1=%u",
          slot, op_id, argc, argc > 0 ? args[0].len : 0, argc > 1 ? args[1].len : 0);

    int32_t ret = FS_ERROR_RESERVED;
    char a1[512] = {0}, a2[512] = {0}, r1[512] = {0}, r2[512] = {0}, p1[512] = {0}, p2[512] = {0};

    pthread_mutex_lock(&g_fs_lock);
    switch (op_id) {
    case FS_OP_OPEN:
        if (argc >= 2 && args[1].len >= 4) {
            uint32_t flags = rd_u32(args[1].ptr);
            if (utf16_to_ascii(args[0].ptr, args[0].len, a1, sizeof(a1)) > 0 &&
                map_modem_path(a1, r1, sizeof(r1)) == 0) {
                ret = do_fs_open(r1, flags);
            } else {
                ret = FS_INVALID_FILENAME;
            }
            ALOGI("FS OPEN '%s' flags=0x%x -> %d", a1, flags, ret);
        }
        goto reply_ret1;

    case FS_OP_OPENHINT: {
        uint8_t hint[8];
        memset(hint, 0, sizeof(hint));
        if (argc >= 3 && args[2].ptr && args[2].len >= 8) {
            memcpy(hint, args[2].ptr, 8);
        }
        if (argc >= 2 && args[1].len >= 4) {
            uint32_t flags = rd_u32(args[1].ptr);
            if (utf16_to_ascii(args[0].ptr, args[0].len, a1, sizeof(a1)) > 0 &&
                map_modem_path(a1, r1, sizeof(r1)) == 0) {
                ret = do_fs_open(r1, flags);
            } else {
                ret = FS_INVALID_FILENAME;
            }
            ALOGI("FS OPENHINT '%s' flags=0x%x -> %d", a1, flags, ret);
        }
        struct out_arg out[2] = {{4, &ret}, {8, hint}};
        send_ccci_stream(ccci_fd, CCCI_FS_TX, slot, op_id, 2, out);
        break;
    }

    case FS_OP_SEEK:
        if (argc >= 3 && args[0].len >= 4 && args[1].len >= 4 && args[2].len >= 4) {
            int h = (int)rd_u32(args[0].ptr);
            int32_t off = (int32_t)rd_u32(args[1].ptr);
            int whence = (int)rd_u32(args[2].ptr);
            if (h > 0 && h < FS_MAX_HANDLES && g_handles[h].used) {
                off_t res = lseek(g_handles[h].fd, off, whence);
                ret = (res < 0) ? FS_ERROR_RESERVED : (int32_t)res;
            } else {
                ret = FS_INVALID_FILE_HANDLE;
            }
        }
        goto reply_ret1;

    case FS_OP_READ:
        if (argc >= 2 && args[0].len >= 4 && args[1].len >= 4) {
            static uint8_t rbuf[FS_BUF_SIZE - 64];
            int h = (int)rd_u32(args[0].ptr);
            uint32_t req = rd_u32(args[1].ptr);
            uint32_t got = 0;
            if (req > sizeof(rbuf)) req = sizeof(rbuf);
            if (h > 0 && h < FS_MAX_HANDLES && g_handles[h].used) {
                ssize_t n = read(g_handles[h].fd, rbuf, req);
                if (n < 0) {
                    ret = FS_ERROR_RESERVED;
                } else {
                    got = (uint32_t)n;
                    ret = FS_NO_ERROR;
                }
            } else {
                ret = FS_INVALID_FILE_HANDLE;
            }
            struct out_arg out[3] = {
                {4, &ret},
                {4, &got},
                {got, rbuf},
            };
            send_ccci_stream(ccci_fd, CCCI_FS_TX, slot, op_id, 3, out);
            break;
        }
        goto reply_ret1;

    case FS_OP_WRITE:
        if (argc >= 3 && args[0].len >= 4 && args[2].len >= 4) {
            int h = (int)rd_u32(args[0].ptr);
            uint32_t want = rd_u32(args[2].ptr);
            uint32_t written = 0;
            if (want > args[1].len) want = args[1].len;
            if (h > 0 && h < FS_MAX_HANDLES && g_handles[h].used) {
                ssize_t n = write(g_handles[h].fd, args[1].ptr, want);
                if (n < 0) {
                    ret = FS_ERROR_RESERVED;
                } else {
                    written = (uint32_t)n;
                    ret = FS_NO_ERROR;
                }
            } else {
                ret = FS_INVALID_FILE_HANDLE;
            }
            struct out_arg out[2] = {
                {4, &ret},
                {4, &written},
            };
            send_ccci_stream(ccci_fd, CCCI_FS_TX, slot, op_id, 2, out);
            break;
        }
        goto reply_ret1;

    case FS_OP_CLOSE:
        if (argc >= 1 && args[0].len >= 4) {
            int h = (int)rd_u32(args[0].ptr);
            if (h > 0 && h < FS_MAX_HANDLES && g_handles[h].used) {
                close(g_handles[h].fd);
                g_handles[h].used = 0;
                ret = FS_NO_ERROR;
            } else {
                ret = FS_INVALID_FILE_HANDLE;
            }
        }
        goto reply_ret1;

    case FS_OP_CLOSEALL:
        for (int i = 1; i < FS_MAX_HANDLES; i++) {
            if (g_handles[i].used) {
                close(g_handles[i].fd);
                g_handles[i].used = 0;
            }
        }
        ret = FS_NO_ERROR;
        goto reply_ret1;

    case FS_OP_CREATEDIR:
        if (argc >= 1 && utf16_to_ascii(args[0].ptr, args[0].len, a1, sizeof(a1)) > 0 &&
            map_modem_path(a1, r1, sizeof(r1)) == 0) {
            resolve_write_path(r1, p1, sizeof(p1));
            ret = (mkdir_p(p1, 0770) == 0) ? FS_NO_ERROR : FS_ERROR_RESERVED;
            ALOGI("FS CREATEDIR '%s' -> %d", a1, ret);
        }
        goto reply_ret1;

    case FS_OP_REMOVEDIR:
        if (argc >= 1 && utf16_to_ascii(args[0].ptr, args[0].len, a1, sizeof(a1)) > 0 &&
            map_modem_path(a1, r1, sizeof(r1)) == 0) {
            resolve_write_path(r1, p1, sizeof(p1));
            ret = (rmdir(p1) == 0) ? FS_NO_ERROR : FS_PATH_NOT_FOUND;
        }
        goto reply_ret1;

    case FS_OP_GETFILESIZE:
        if (argc >= 1 && args[0].len >= 4) {
            int h = (int)rd_u32(args[0].ptr);
            uint32_t sz = 0;
            struct stat st;
            if (h > 0 && h < FS_MAX_HANDLES && g_handles[h].used && fstat(g_handles[h].fd, &st) == 0) {
                sz = (uint32_t)st.st_size;
                ret = FS_NO_ERROR;
            } else {
                ret = FS_INVALID_FILE_HANDLE;
            }
            struct out_arg out[2] = {
                {4, &ret},
                {4, &sz},
            };
            send_ccci_stream(ccci_fd, CCCI_FS_TX, slot, op_id, 2, out);
            break;
        }
        goto reply_ret1;

    case FS_OP_GETFOLDERSIZE:
    case FS_OP_COUNT: {
        uint32_t val = 0;
        if (argc >= 1 && utf16_to_ascii(args[0].ptr, args[0].len, a1, sizeof(a1)) > 0 &&
            map_modem_path(a1, r1, sizeof(r1)) == 0) {
            resolve_read_path(r1, p1, sizeof(p1));
            DIR *d = opendir(p1);
            if (d) {
                struct dirent *de;
                while ((de = readdir(d)) != NULL) {
                    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
                    if (op_id == FS_OP_COUNT) {
                        val++;
                    } else {
                        char child[640];
                        struct stat st;
                        snprintf(child, sizeof(child), "%s/%s", p1, de->d_name);
                        if (stat(child, &st) == 0 && S_ISREG(st.st_mode)) {
                            val += (uint32_t)st.st_size;
                        }
                    }
                }
                closedir(d);
                ret = (int32_t)val;
            } else {
                ret = FS_PATH_NOT_FOUND;
            }
        }
        ALOGI("FS %s '%s' -> %d", op_id == FS_OP_COUNT ? "COUNT" : "GETFOLDERSIZE", a1, ret);
        goto reply_ret1;
    }

    case FS_OP_RENAME:
    case FS_OP_MOVE:
        if (argc >= 2 &&
            utf16_to_ascii(args[0].ptr, args[0].len, a1, sizeof(a1)) > 0 &&
            utf16_to_ascii(args[1].ptr, args[1].len, a2, sizeof(a2)) > 0 &&
            map_modem_path(a1, r1, sizeof(r1)) == 0 &&
            map_modem_path(a2, r2, sizeof(r2)) == 0) {
            copy_to_overlay_if_needed(r1, p1, sizeof(p1));
            resolve_write_path(r2, p2, sizeof(p2));
            ensure_parent_dir(p2);
            ret = (rename(p1, p2) == 0) ? FS_NO_ERROR : FS_FILE_NOT_FOUND;
            ALOGI("FS RENAME/MOVE '%s' -> '%s' = %d", a1, a2, ret);
        }
        goto reply_ret1;

    case FS_OP_GETDISKINFO: {
        uint8_t info[84];
        memset(info, 0, sizeof(info));
        struct statfs sfs;
        if (statfs("/data/nvram_overlay", &sfs) == 0) {
            uint32_t spc = (uint32_t)(sfs.f_bsize >> 9);
            if (spc == 0) spc = 8;
            uint32_t total = (uint32_t)(sfs.f_blocks > 0x100000 ? 0x100000 : sfs.f_blocks);
            wr_u32(info + 0x30, 512U);   /* BytesPerSector */
            wr_u32(info + 0x34, spc);    /* SectorsPerCluster */
            wr_u32(info + 0x38, total);  /* TotalClusters */
            wr_u32(info + 0x40, 512U);   /* FreeClusters (matches stock ccci_fsd) */
            ret = FS_NO_ERROR;
        }
        ALOGI("FS GETDISKINFO -> ret=%d len=%zu", ret, sizeof(info));
        struct out_arg out[2] = {{4, &ret}, {sizeof(info), info}};
        send_ccci_stream(ccci_fd, CCCI_FS_TX, slot, op_id, 2, out);
        break;
    }

    case FS_OP_DELETE:
    case FS_OP_XDELETE:
        if (argc >= 1 && utf16_to_ascii(args[0].ptr, args[0].len, a1, sizeof(a1)) > 0 &&
            map_modem_path(a1, r1, sizeof(r1)) == 0) {
            resolve_write_path(r1, p1, sizeof(p1));
            if (unlink(p1) == 0 || rmdir(p1) == 0 || errno == ENOENT) {
                ret = FS_NO_ERROR;
            } else {
                ret = FS_ERROR_RESERVED;
            }
            ALOGI("FS DELETE '%s' -> %d", a1, ret);
        }
        goto reply_ret1;

    case FS_OP_GETATTRIBUTES:
        if (argc >= 1 && utf16_to_ascii(args[0].ptr, args[0].len, a1, sizeof(a1)) > 0 &&
            map_modem_path(a1, r1, sizeof(r1)) == 0) {
            struct stat st;
            resolve_read_path(r1, p1, sizeof(p1));
            if (stat(p1, &st) == 0) {
                ret = S_ISDIR(st.st_mode) ? 0x10 : 0x20; /* ATTR_DIR / ATTR_ARCHIVE */
            } else {
                ret = FS_FILE_NOT_FOUND;
            }
        }
        goto reply_ret1;

    case FS_OP_FINDFIRST: {
        uint8_t fbuf[600];
        uint8_t dos[52];
        uint32_t flen = 0;
        memset(fbuf, 0, sizeof(fbuf));
        memset(dos, 0, sizeof(dos));
        if (argc >= 1 && utf16_to_ascii(args[0].ptr, args[0].len, a1, sizeof(a1)) > 0 &&
            map_modem_path(a1, r1, sizeof(r1)) == 0) {
            char *slash = strrchr(r1, '/');
            char pat[128] = "*";
            if (slash) {
                snprintf(pat, sizeof(pat), "%s", slash + 1);
                *slash = '\0';
            }
            resolve_read_path(r1, p1, sizeof(p1));
            DIR *d = opendir(p1);
            int idx = -1;
            if (d) {
                struct dirent *de;
                while ((de = readdir(d)) != NULL) {
                    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
                    if (pattern_match_simple(de->d_name, pat)) {
                        for (int i = 1; i < FS_MAX_FINDS; i++) {
                            if (!g_finds[i].used) {
                                g_finds[i].used = 1;
                                g_finds[i].dir = d;
                                snprintf(g_finds[i].dir_path, sizeof(g_finds[i].dir_path), "%s", p1);
                                snprintf(g_finds[i].pattern, sizeof(g_finds[i].pattern), "%s", pat);
                                idx = i;
                                break;
                            }
                        }
                        if (idx > 0) {
                            char child[640];
                            struct stat st;
                            snprintf(child, sizeof(child), "%s/%s", p1, de->d_name);
                            if (stat(child, &st) == 0) {
                                dos[11] = S_ISDIR(st.st_mode) ? 0x10 : 0x20;
                                wr_u32(dos + 44, (uint32_t)st.st_size);
                            }
                            flen = (uint32_t)ascii_to_utf16(de->d_name, fbuf, sizeof(fbuf));
                            ret = idx;
                        }
                        break;
                    }
                }
                if (idx < 0) {
                    closedir(d);
                    ret = FS_NO_MORE_FILES;
                }
            } else {
                ret = FS_PATH_NOT_FOUND;
            }
        }
        ALOGI("FS FINDFIRST '%s' -> ret=%d flen=%u", a1, ret, flen);
        struct out_arg out[3] = {{4, &ret}, {sizeof(dos), dos}, {flen, fbuf}};
        send_ccci_stream(ccci_fd, CCCI_FS_TX, slot, op_id, 3, out);
        break;
    }

    case FS_OP_FINDNEXT: {
        uint8_t fbuf[600];
        uint8_t dos[52];
        uint32_t flen = 0;
        memset(fbuf, 0, sizeof(fbuf));
        memset(dos, 0, sizeof(dos));
        if (argc >= 1 && args[0].len >= 4) {
            int idx = (int)rd_u32(args[0].ptr);
            ret = FS_NO_MORE_FILES;
            if (idx > 0 && idx < FS_MAX_FINDS && g_finds[idx].used) {
                struct dirent *de;
                while ((de = readdir(g_finds[idx].dir)) != NULL) {
                    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
                    if (pattern_match_simple(de->d_name, g_finds[idx].pattern)) {
                        char child[640];
                        struct stat st;
                        snprintf(child, sizeof(child), "%s/%s", g_finds[idx].dir_path, de->d_name);
                        if (stat(child, &st) == 0) {
                            dos[11] = S_ISDIR(st.st_mode) ? 0x10 : 0x20;
                            wr_u32(dos + 44, (uint32_t)st.st_size);
                        }
                        flen = (uint32_t)ascii_to_utf16(de->d_name, fbuf, sizeof(fbuf));
                        ret = FS_NO_ERROR;
                        break;
                    }
                }
            }
        }
        ALOGI("FS FINDNEXT -> ret=%d flen=%u", ret, flen);
        struct out_arg out[3] = {{4, &ret}, {sizeof(dos), dos}, {flen, fbuf}};
        send_ccci_stream(ccci_fd, CCCI_FS_TX, slot, op_id, 3, out);
        break;
    }

    case FS_OP_FINDCLOSE:
        if (argc >= 1 && args[0].len >= 4) {
            int idx = (int)rd_u32(args[0].ptr);
            if (idx > 0 && idx < FS_MAX_FINDS && g_finds[idx].used) {
                closedir(g_finds[idx].dir);
                g_finds[idx].used = 0;
                ret = FS_NO_ERROR;
            }
        }
        goto reply_ret1;

    case FS_OP_LOCKFAT:
    case FS_OP_UNLOCKALL:
    case FS_OP_SHUTDOWN:
    case FS_OP_CLEARDISKFLAG:
    case FS_OP_SETDISKFLAG:
        ret = FS_NO_ERROR;
        ALOGI("FS noop op=0x%x -> 0", op_id);
        goto reply_ret1;

    case FS_OP_GETDRIVE:
        if (argc >= 3 && args[0].len >= 4 && args[1].len >= 4) {
            uint32_t type = rd_u32(args[0].ptr);
            uint32_t serial = rd_u32(args[1].ptr);
            /* Match MTK GetDrive: 0x04 -> Z (nvdata), others -> Z/X/Y */
            if (type == 4) ret = 'Z';
            else if (serial == 1) ret = 'Z';
            else if (serial == 2) ret = 'X';
            else ret = 'Y';
            ALOGI("FS GETDRIVE type=0x%x serial=%u -> '%c'", type, serial, (char)ret);
        } else {
            ret = 'Z';
        }
        goto reply_ret1;

    case FS_OP_GETCLUSTERSIZE:
        ret = 4096;
        goto reply_ret1;

    case FS_OP_RESTORE:
    case FS_OP_BIN_REGION_ACCESS:
        ret = FS_NO_ERROR;
        ALOGI("FS noop op=0x%x -> 0", op_id);
        goto reply_ret1;

    case FS_OP_GET_FILE_DETAIL: {
        uint8_t detail[24];
        memset(detail, 0, sizeof(detail));
        ret = FS_NO_ERROR;
        ALOGI("FS GET_FILE_DETAIL -> 0 (24B zeroed)");
        struct out_arg out[2] = {{4, &ret}, {sizeof(detail), detail}};
        send_ccci_stream(ccci_fd, CCCI_FS_TX, slot, op_id, 2, out);
        break;
    }

    case FS_OP_CMPT_READ:
        if (argc >= 2 && args[1].len >= 36) {
            /* Exact 40-byte param layout from stock_ccci_fsd 0x18874..0x188f4 */
            static uint8_t rbuf[FS_BUF_SIZE - 64];
            const uint8_t *p = args[1].ptr;
            uint32_t opid_map = rd_u32(p + 0x00);
            uint32_t oflag    = rd_u32(p + 0x0c);
            int32_t  off      = (int32_t)rd_u32(p + 0x14);
            int32_t  wh       = (int32_t)rd_u32(p + 0x18);
            uint32_t want     = rd_u32(p + 0x20);
            uint32_t ret_map  = 0;
            int32_t  op_ret   = FS_NO_ERROR;
            uint32_t file_size = 0;
            uint32_t got      = 0;
            int fd = -1;
            if (want > sizeof(rbuf)) want = sizeof(rbuf);

            if (utf16_to_ascii(args[0].ptr, args[0].len, a1, sizeof(a1)) <= 0 ||
                map_modem_path(a1, r1, sizeof(r1)) != 0) {
                op_ret = FS_INVALID_FILENAME;
            } else {
                if (opid_map & 0x01U) {
                    resolve_read_path(r1, p1, sizeof(p1));
                    fd = open(p1, O_RDONLY);
                    if (fd < 0) {
                        op_ret = (errno == ENOENT) ? FS_FILE_NOT_FOUND : FS_PATH_NOT_FOUND;
                    } else {
                        ret_map |= 0x01U;
                    }
                }
                if (op_ret == FS_NO_ERROR && fd >= 0 && (opid_map & 0x02U)) {
                    struct stat st;
                    if (fstat(fd, &st) == 0) {
                        file_size = (uint32_t)st.st_size;
                        ret_map |= 0x02U;
                    } else {
                        op_ret = FS_ERROR_RESERVED;
                    }
                }
                if (op_ret == FS_NO_ERROR && fd >= 0 && (opid_map & 0x04U)) {
                    if (lseek(fd, (off_t)off, (int)wh) >= 0) {
                        ret_map |= 0x04U;
                    } else {
                        op_ret = FS_ERROR_RESERVED;
                    }
                }
                if (op_ret == FS_NO_ERROR && fd >= 0 && (opid_map & 0x08U)) {
                    ssize_t n = read(fd, rbuf, want);
                    if (n >= 0) {
                        got = (uint32_t)n;
                        ret_map |= 0x08U;
                    } else {
                        op_ret = FS_ERROR_RESERVED;
                    }
                }
                if (fd >= 0) {
                    close(fd);
                    if (op_ret == FS_NO_ERROR && (opid_map & 0x10U)) {
                        ret_map |= 0x10U;
                    }
                }
            }
            ALOGI("FS CMPT_READ '%s' map=0x%x flag=0x%x off=%d wh=%d want=%u -> rmap=0x%x ret=%d sz=%u got=%u",
                  a1, opid_map, oflag, off, wh, want, ret_map, op_ret, file_size, got);
            uint32_t ret_pair[2] = { ret_map, (uint32_t)op_ret };
            struct out_arg out[4] = {
                {8, ret_pair},
                {4, &file_size},
                {4, &got},
                {got, rbuf},
            };
            send_ccci_stream(ccci_fd, CCCI_FS_TX, slot, op_id, 4, out);
            break;
        }
        goto reply_ret1;

    case FS_OP_CMPT_WRITE:
        if (argc >= 2 && args[1].len >= 36) {
            /* Exact 44-byte param layout from stock_ccci_fsd 0x16d70..0x16dfc & 0xc280..0xc408 */
            const uint8_t *p = args[1].ptr;
            uint32_t opid_map = rd_u32(p + 0x00);
            uint32_t oflag    = rd_u32(p + 0x0c);
            int32_t  off      = (int32_t)rd_u32(p + 0x10);
            int32_t  wh       = (int32_t)rd_u32(p + 0x14);
            uint32_t want     = rd_u32(p + 0x1c);
            int32_t  in_h     = (int32_t)rd_u32(p + 0x20);
            const uint8_t *wptr = (argc >= 3) ? args[2].ptr : NULL;
            uint32_t wlen     = (argc >= 3) ? args[2].len : 0;
            if (want > wlen) want = wlen;
            uint32_t ret_map  = 0;
            int32_t  op_ret   = FS_NO_ERROR;
            int32_t  out_h    = -1;
            uint32_t written  = 0;

            if (utf16_to_ascii(args[0].ptr, args[0].len, a1, sizeof(a1)) <= 0 ||
                map_modem_path(a1, r1, sizeof(r1)) != 0) {
                if (in_h > 0 && in_h < FS_MAX_HANDLES && g_handles[in_h].used) {
                    out_h = in_h;
                } else {
                    op_ret = FS_INVALID_FILENAME;
                }
            } else {
                if (in_h > 0 && in_h < FS_MAX_HANDLES && g_handles[in_h].used) {
                    out_h = in_h;
                } else if (opid_map & 0x01U) {
                    int h = do_fs_open(r1, oflag);
                    if (h > 0) {
                        out_h = h;
                        ret_map |= 0x01U;
                    } else {
                        op_ret = h;
                    }
                } else {
                    op_ret = FS_INVALID_FILE_HANDLE;
                }
            }
            if (op_ret == FS_NO_ERROR && out_h > 0 && (opid_map & 0x04U)) {
                if (lseek(g_handles[out_h].fd, (off_t)off, (int)wh) >= 0) {
                    ret_map |= 0x04U;
                } else {
                    op_ret = FS_ERROR_RESERVED;
                }
            }
            if (op_ret == FS_NO_ERROR && out_h > 0 && (opid_map & 0x20U)) {
                if (wptr && want > 0) {
                    ssize_t n = write(g_handles[out_h].fd, wptr, want);
                    if (n >= 0) {
                        written = (uint32_t)n;
                        ret_map |= 0x20U;
                    } else {
                        op_ret = FS_ERROR_RESERVED;
                    }
                } else {
                    ret_map |= 0x20U;
                }
            }
            if (op_ret == FS_NO_ERROR && out_h > 0 && (opid_map & 0x10U)) {
                close(g_handles[out_h].fd);
                g_handles[out_h].used = 0;
                ret_map |= 0x10U;
            }
            ALOGI("FS CMPT_WRITE '%s' map=0x%x flag=0x%x off=%d wh=%d want=%u in_h=%d -> rmap=0x%x ret=%d h=%d w=%u",
                  a1, opid_map, oflag, off, wh, want, in_h, ret_map, op_ret, out_h, written);
            uint32_t ret_pair[2] = { ret_map, (uint32_t)op_ret };
            struct out_arg out[3] = {
                {8, ret_pair},
                {4, &out_h},
                {4, &written},
            };
            send_ccci_stream(ccci_fd, CCCI_FS_TX, slot, op_id, 3, out);
            break;
        }
        goto reply_ret1;

    default:
        ALOGW("FS unhandled op_id=0x%x argc=%u", op_id, argc);
        ret = FS_ERROR_RESERVED;
        goto reply_ret1;
    }

    pthread_mutex_unlock(&g_fs_lock);
    return;

reply_ret1:
    {
        struct out_arg out[1] = {{4, &ret}};
        send_ccci_stream(ccci_fd, CCCI_FS_TX, slot, op_id, 1, out);
    }
    pthread_mutex_unlock(&g_fs_lock);
}

static void *fs_thread_fn(void *arg) {
    (void)arg;
    int fd = open("/dev/ccci_fs", O_RDWR);
    if (fd < 0) {
        ALOGE("open /dev/ccci_fs failed: %d (%s)", errno, strerror(errno));
        return NULL;
    }
    ALOGI("ccci_fs thread started (fd=%d)", fd);

    uint8_t rx[sizeof(struct ccci_header) + 4 + CCCI_MTU + 256];
    for (;;) {
        ssize_t n = read(fd, rx, sizeof(rx));
        if (n < 0) {
            if (errno == EINTR) continue;
            ALOGE("read /dev/ccci_fs failed: %d (%s)", errno, strerror(errno));
            usleep(100000);
            continue;
        }
        if ((size_t)n < sizeof(struct ccci_header) + 4) continue;

        struct ccci_header hdr;
        memcpy(&hdr, rx, sizeof(hdr));
        uint32_t slot = hdr.reserved;
        if (slot >= FS_MAX_SLOTS) {
            ALOGW("FS invalid slot %u", slot);
            continue;
        }
        struct fs_slot *s = &g_fs_slots[slot];
        const uint8_t *src;
        uint32_t plen;
        if (!s->active) {
            s->len = 0;
            s->active = 1;
            src = rx + sizeof(struct ccci_header);
            plen = (uint32_t)n - (uint32_t)sizeof(struct ccci_header);
        } else {
            /* Continuation chunks repeat the 4-byte op_id after ccci_header */
            src = rx + sizeof(struct ccci_header) + 4;
            plen = (uint32_t)n - (uint32_t)(sizeof(struct ccci_header) + 4);
        }
        if (s->len + plen > FS_BUF_SIZE) {
            ALOGE("FS slot %u overflow (%u+%u)", slot, s->len, plen);
            s->len = 0;
            s->active = 0;
            continue;
        }
        memcpy(s->buf + s->len, src, plen);
        s->len += plen;

        if ((hdr.data[0] & FS_PACKET_MORE_BIT) == 0) {
            uint32_t total = s->len;
            s->len = 0;
            s->active = 0;
            handle_fs_request(fd, slot, s->buf, total);
        }
    }
    close(fd);
    return NULL;
}

static void *rpc_thread_fn(void *arg) {
    (void)arg;
    int fd = open("/dev/ccci_rpc", O_RDWR);
    if (fd < 0) {
        ALOGE("open /dev/ccci_rpc failed: %d (%s)", errno, strerror(errno));
        return NULL;
    }
    ALOGI("ccci_rpc thread started (fd=%d)", fd);

    uint8_t rx[sizeof(struct ccci_header) + CCCI_MTU + 256];
    for (;;) {
        ssize_t n = read(fd, rx, sizeof(rx));
        if (n < 0) {
            if (errno == EINTR) continue;
            ALOGE("read /dev/ccci_rpc failed: %d (%s)", errno, strerror(errno));
            usleep(100000);
            continue;
        }
        if ((size_t)n < sizeof(struct ccci_header) + 8) continue;

        struct ccci_header hdr;
        memcpy(&hdr, rx, sizeof(hdr));
        uint32_t op_id = 0, argc = 0;
        struct tlv_arg args[FS_MAX_ARGS];
        memset(args, 0, sizeof(args));
        if (parse_tlvs(rx + sizeof(hdr), (uint32_t)n - (uint32_t)sizeof(hdr),
                       &op_id, &argc, args) < 0) {
            ALOGW("RPC malformed pkt len=%zd", n);
            continue;
        }

        if (op_id == IPC_RPC_QUERY_AP_SYS_PROPERTY && argc >= 1) {
            char key[PROPERTY_KEY_MAX] = {0};
            char val[PROPERTY_VALUE_MAX] = {0};
            size_t klen = args[0].len < sizeof(key) - 1 ? args[0].len : sizeof(key) - 1;
            memcpy(key, args[0].ptr, klen);
            int32_t ret = property_get(key, val, "");
            if (ret <= 0) {
                const char *fallback = NULL;
                if (strcmp(key, "ro.product.vendor.name") == 0) fallback = "cactus";
                else if (strcmp(key, "ro.product.vendor.device") == 0) fallback = "certus";
                else if (strcmp(key, "ro.product.vendor.model") == 0) fallback = "Redmi 6A";
                else if (strcmp(key, "ro.product.vendor.brand") == 0) fallback = "xiaomi";
                else if (strcmp(key, "ro.product.vendor.manufacturer") == 0) fallback = "xiaomi";
                else if (strcmp(key, "ro.product.board") == 0) fallback = "certus";
                if (fallback) {
                    snprintf(val, sizeof(val), "%s", fallback);
                    ret = (int32_t)strlen(val);
                }
            }
            ALOGI("RPC QUERY_PROP '%s' -> '%s' (ret=%d)", key, val, ret);
            struct out_arg out[2] = {
                {4, &ret},
                {(uint32_t)strlen(val) + 1, val},
            };
            send_ccci_stream(fd, CCCI_RPC_TX, hdr.reserved, op_id, 2, out);
        } else {
            ALOGW("RPC unhandled op_id=0x%x argc=%u", op_id, argc);
            int32_t ret = -1;
            struct out_arg out[1] = {{4, &ret}};
            send_ccci_stream(fd, CCCI_RPC_TX, hdr.reserved, op_id, 1, out);
        }
    }
    close(fd);
    return NULL;
}

static void init_ccb_users(void) {
    int ccb_fd = open("/dev/ccci_ccb_ctrl", O_RDWR);
    if (ccb_fd < 0) {
        ALOGW("open /dev/ccci_ccb_ctrl failed: %d (%s)", errno, strerror(errno));
        return;
    }
    unsigned int ccb_len = 0;
    if (ioctl(ccb_fd, CCCI_IOC_GET_CCB_CONFIG_LENGTH, &ccb_len) < 0 || ccb_len == 0) {
        ALOGW("CCCI_IOC_GET_CCB_CONFIG_LENGTH failed: len=%u errno=%d", ccb_len, errno);
        close(ccb_fd);
        return;
    }
    if (ccb_len > 128) ccb_len = 128;

    struct ccci_ccb_config cfgs[128];
    for (unsigned int i = 0; i < ccb_len; i++) {
        memset(&cfgs[i], 0, sizeof(cfgs[i]));
        cfgs[i].user_id = i;
        if (ioctl(ccb_fd, CCCI_IOC_GET_CCB_CONFIG, &cfgs[i]) < 0) {
            ALOGW("CCCI_IOC_GET_CCB_CONFIG[%u] failed: errno=%d", i, errno);
            close(ccb_fd);
            return;
        }
    }

    /* Initialize SMEM_USER_CCB_DHL(0), MD_MONITOR(1), META(2) matching libccci_util.so */
    for (unsigned int u = 0; u < 3; u++) {
        struct ccb_ctrl_info info;
        memset(&info, 0, sizeof(info));
        info.user_id = u;
        if (ioctl(ccb_fd, CCCI_IOC_CCB_CTRL_INFO, &info) < 0 || info.ctrl_length == 0) {
            ALOGW("CCCI_IOC_CCB_CTRL_INFO(user=%u) failed: errno=%d", u, errno);
            continue;
        }
        void *base = mmap(NULL, info.ctrl_length, PROT_READ | PROT_WRITE, MAP_SHARED, ccb_fd, 0);
        if (base == MAP_FAILED) {
            ALOGW("mmap /dev/ccci_ccb_ctrl len=%u failed: errno=%d", info.ctrl_length, errno);
            continue;
        }
        uint32_t *entry = (uint32_t *)((uint8_t *)base + info.ctrl_offset * 64U);
        unsigned int count = 0;
        for (unsigned int i = 0; i < ccb_len; i++) {
            if (cfgs[i].user_id != u) continue;
            if ((uint8_t *)(entry + 16) > (uint8_t *)base + info.ctrl_length) {
                ALOGW("CCB user=%u overflow at entry %u", u, count);
                break;
            }
            memset(entry, 0, 64);
            entry[5]  = cfgs[i].dl_page_size;
            entry[6]  = cfgs[i].dl_buff_size;
            entry[7]  = CCB_MAGIC_GUARD;
            entry[13] = cfgs[i].ul_page_size;
            entry[14] = cfgs[i].ul_buff_size;
            entry[15] = CCB_MAGIC_GUARD;
            entry += 16;
            count++;
        }
        munmap(base, info.ctrl_length);
        ALOGI("CCB user=%u initialized (%u entries, ctrl_off=%u len=%u)",
              u, count, info.ctrl_offset, info.ctrl_length);
    }
    close(ccb_fd);
}

static int g_tty_fd = -1;
static int g_ptmx_fd = -1;
static int g_at_bridge_started = 0;

static ssize_t write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = write(fd, p + sent, len - sent);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) {
                usleep(5000);
                continue;
            }
            return -1;
        }
        sent += (size_t)w;
    }
    return (ssize_t)sent;
}

static void drain_at_cmd(int fd, const char *cmd, char *resp, size_t resp_sz, int wait_ms) {
    if (resp && resp_sz > 0) resp[0] = '\0';
    if (cmd && cmd[0]) {
        write_all_fd(fd, cmd, strlen(cmd));
    }
    size_t pos = 0;
    int elapsed = 0;
    while (elapsed < wait_ms) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 100);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            char tmp[256];
            ssize_t n = read(fd, tmp, sizeof(tmp) - 1);
            if (n > 0) {
                tmp[n] = '\0';
                if (resp && pos + (size_t)n < resp_sz) {
                    memcpy(resp + pos, tmp, (size_t)n);
                    pos += (size_t)n;
                    resp[pos] = '\0';
                }
                if (resp && (strstr(resp, "\nOK") || strstr(resp, "OK\r") ||
                             strstr(resp, "ERROR"))) {
                    break;
                }
            }
        }
        elapsed += 100;
    }
}

static void forward_rild_line(int tty_fd, const char *line, size_t len) {
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) len--;
    if (len == 0) return;

    char cmd[256];
    size_t cpy = len < sizeof(cmd) - 1 ? len : sizeof(cmd) - 1;
    memcpy(cmd, line, cpy);
    cmd[cpy] = '\0';

    if (strcasecmp(cmd, "AT+CFUN=1") == 0) {
        ALOGI("AT bridge: AT+CFUN=1 -> AT+EFUN=1");
        write_all_fd(tty_fd, "AT+EFUN=1\r\n", 11);
    } else if (strcasecmp(cmd, "AT+CFUN=0") == 0) {
        ALOGI("AT bridge: AT+CFUN=0 -> AT+EFUN=0");
        write_all_fd(tty_fd, "AT+EFUN=0\r\n", 11);
    } else if (strcasecmp(cmd, "AT+CFUN?") == 0) {
        ALOGI("AT bridge: AT+CFUN? -> AT+EFUN?");
        write_all_fd(tty_fd, "AT+EFUN?\r\n", 10);
    } else {
        write_all_fd(tty_fd, line, len);
        write_all_fd(tty_fd, "\r", 1);
    }
}

static int map_3gpp_act_to_ril_tech(int act) {
    switch (act) {
    case 0: return 1;  /* GSM -> GPRS */
    case 1: return 1;  /* GSM Compact -> GPRS */
    case 2: return 3;  /* UTRAN -> UMTS */
    case 3: return 2;  /* GSM w/EGPRS -> EDGE */
    case 4: return 9;  /* UTRAN w/HSDPA -> HSDPA */
    case 5: return 10; /* UTRAN w/HSUPA -> HSUPA */
    case 6: return 11; /* UTRAN w/HSDPA+HSUPA -> HSPA */
    case 7: return 14; /* E-UTRAN -> LTE (ServiceState.isGsm(14) == true) */
    default: return act;
    }
}

static int map_reg_stat(int st) {
    /* MTK LTE/CSFB reports 6 (SMS-only home) / 7 (SMS-only roaming) */
    if (st == 6) return 1;
    if (st == 7) return 5;
    return st;
}

static void forward_modem_line(int ptmx_fd, const char *line, size_t len) {
    char buf[512];
    size_t cpy = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
    memcpy(buf, line, cpy);
    buf[cpy] = '\0';

    /* Strip trailing CR/LF for matching */
    size_t tlen = cpy;
    while (tlen > 0 && (buf[tlen - 1] == '\r' || buf[tlen - 1] == '\n')) {
        buf[--tlen] = '\0';
    }

    int commas = 0;
    for (size_t i = 0; i < tlen; i++) {
        if (buf[i] == ',') commas++;
    }

    if (strncmp(buf, "+CSQ:", 5) == 0) {
        int rssi = 99, ber = 99;
        if (commas == 1 && sscanf(buf, "+CSQ: %d , %d", &rssi, &ber) == 2) {
            char out[128];
            int n = snprintf(out, sizeof(out),
                             "+CSQ: %d,%d,-1,-1,-1,-1,-1,99,2147483647,2147483647,2147483647,2147483647\r\n",
                             rssi, ber);
            if (n > 0) write_all_fd(ptmx_fd, out, (size_t)n);
            return;
        }
    } else if (strncmp(buf, "+EFUN:", 6) == 0) {
        int ef = 0;
        if (sscanf(buf, "+EFUN: %d", &ef) == 1) {
            char out[32];
            int n = snprintf(out, sizeof(out), "+CFUN: %d\r\n", ef > 0 ? 1 : 0);
            if (n > 0) write_all_fd(ptmx_fd, out, (size_t)n);
            return;
        }
    } else if (strncmp(buf, "+CREG:", 6) == 0 || strncmp(buf, "+CGREG:", 7) == 0) {
        const char *tag = (buf[2] == 'R') ? "+CREG" : "+CGREG";
        int r_n = 0, st = 0, act = 0;
        char lac[32], ci[32], out[160];
        if (sscanf(buf, buf[2] == 'R' ?
                   "+CREG: %d , %d , \"%31[^\"]\" , \"%31[^\"]\" , %d" :
                   "+CGREG: %d , %d , \"%31[^\"]\" , \"%31[^\"]\" , %d",
                   &r_n, &st, lac, ci, &act) == 5) {
            /* KitKat libreference-ril parses registration AcT via at_tok_nexthexint (base 16) */
            int n = snprintf(out, sizeof(out), "%s: %d,%d,\"%s\",\"%s\",%x\r\n",
                             tag, r_n, map_reg_stat(st), lac, ci, map_3gpp_act_to_ril_tech(act));
            if (n > 0) write_all_fd(ptmx_fd, out, (size_t)n);
            return;
        } else if (sscanf(buf, buf[2] == 'R' ?
                          "+CREG: %d , \"%31[^\"]\" , \"%31[^\"]\" , %d" :
                          "+CGREG: %d , \"%31[^\"]\" , \"%31[^\"]\" , %d",
                          &st, lac, ci, &act) == 4) {
            int n = snprintf(out, sizeof(out), "%s: %d,\"%s\",\"%s\",%x\r\n",
                             tag, map_reg_stat(st), lac, ci, map_3gpp_act_to_ril_tech(act));
            if (n > 0) write_all_fd(ptmx_fd, out, (size_t)n);
            return;
        } else if (commas == 1 &&
                   sscanf(buf, buf[2] == 'R' ? "+CREG: %d , %d" : "+CGREG: %d , %d",
                          &r_n, &st) == 2) {
            int n = snprintf(out, sizeof(out), "%s: %d,%d\r\n", tag, r_n, map_reg_stat(st));
            if (n > 0) write_all_fd(ptmx_fd, out, (size_t)n);
            return;
        } else if (commas == 0 &&
                   sscanf(buf, buf[2] == 'R' ? "+CREG: %d" : "+CGREG: %d", &st) == 1) {
            int n = snprintf(out, sizeof(out), "%s: %d\r\n", tag, map_reg_stat(st));
            if (n > 0) write_all_fd(ptmx_fd, out, (size_t)n);
            return;
        }
    } else if (strncmp(buf, "+COPS:", 6) == 0 && commas == 3) {
        int mode = 0, fmt = 0, act = 0;
        char oper[64], out[160];
        if (sscanf(buf, "+COPS: %d , %d , \"%63[^\"]\" , %d", &mode, &fmt, oper, &act) == 4) {
            int n = snprintf(out, sizeof(out), "+COPS: %d,%d,\"%s\",%d\r\n",
                             mode, fmt, oper, map_3gpp_act_to_ril_tech(act));
            if (n > 0) write_all_fd(ptmx_fd, out, (size_t)n);
            return;
        }
    }

    write_all_fd(ptmx_fd, line, len);
}

static void *at_bridge_thread_fn(void *arg) {
    (void)arg;
    char rild_buf[1024];
    size_t rild_len = 0;
    char md_buf[2048];
    size_t md_len = 0;
    int ptmx_hup = 0;

    ALOGI("AT bridge thread running (tty_fd=%d ptmx_fd=%d -> /dev/radio/at0)",
          g_tty_fd, g_ptmx_fd);

    for (;;) {
        struct pollfd pfds[2];
        int nfds = 0;
        int tty_idx = -1, pty_idx = -1;

        if (g_tty_fd >= 0) {
            tty_idx = nfds;
            pfds[nfds].fd = g_tty_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (g_ptmx_fd >= 0 && !ptmx_hup) {
            pty_idx = nfds;
            pfds[nfds].fd = g_ptmx_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int pr = poll(pfds, (nfds_t)nfds, ptmx_hup ? 50 : -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            usleep(50000);
            continue;
        }
        if (pr == 0 && ptmx_hup) {
            /* Retry polling PTY master to detect rild reopening /dev/radio/at0 */
            ptmx_hup = 0;
            continue;
        }

        if (tty_idx >= 0 && (pfds[tty_idx].revents & POLLIN)) {
            char tmp[512];
            ssize_t n = read(g_tty_fd, tmp, sizeof(tmp));
            if (n > 0) {
                for (ssize_t i = 0; i < n; i++) {
                    char c = tmp[i];
                    if (md_len < sizeof(md_buf) - 1) {
                        md_buf[md_len++] = c;
                    }
                    if (c == '\n' || md_len >= sizeof(md_buf) - 1) {
                        if (!ptmx_hup) {
                            forward_modem_line(g_ptmx_fd, md_buf, md_len);
                        }
                        md_len = 0;
                    }
                }
            }
        }

        if (pty_idx >= 0 && (pfds[pty_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (pfds[pty_idx].revents & POLLIN) {
                char tmp[256];
                ssize_t n = read(g_ptmx_fd, tmp, sizeof(tmp));
                if (n <= 0) {
                    if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
                        continue;
                    }
                    ptmx_hup = 1;
                    rild_len = 0;
                } else {
                    for (ssize_t i = 0; i < n; i++) {
                        unsigned char c = (unsigned char)tmp[i];
                        if (c == 0x1a || c == 0x1b) {
                            /* Flush SMS PDU terminator / ESC immediately */
                            if (rild_len > 0) {
                                write_all_fd(g_tty_fd, rild_buf, rild_len);
                                rild_len = 0;
                            }
                            write_all_fd(g_tty_fd, &c, 1);
                        } else if (c == '\r' || c == '\n') {
                            if (rild_len > 0) {
                                forward_rild_line(g_tty_fd, rild_buf, rild_len);
                                rild_len = 0;
                            }
                        } else if (rild_len < sizeof(rild_buf) - 1) {
                            rild_buf[rild_len++] = (char)c;
                        }
                    }
                }
            } else {
                ptmx_hup = 1;
                rild_len = 0;
            }
        }
    }
    return NULL;
}

static void init_modem_at_and_bridge(void) {
    if (g_at_bridge_started) return;

    int tfd = open("/dev/ttyC0", O_RDWR | O_NOCTTY);
    if (tfd < 0) {
        ALOGE("open /dev/ttyC0 failed: %d (%s)", errno, strerror(errno));
        return;
    }
    if (isatty(tfd)) {
        struct termios tio;
        if (tcgetattr(tfd, &tio) == 0) {
            tio.c_iflag = 0;
            tio.c_oflag = 0;
            tio.c_lflag = 0;
            tio.c_cflag = CS8 | CREAD | CLOCAL;
            tio.c_cc[VMIN] = 1;
            tio.c_cc[VTIME] = 0;
            tcsetattr(tfd, TCSANOW, &tio);
        }
    }

    char resp[512];
    drain_at_cmd(tfd, "AT\r\n", resp, sizeof(resp), 800);
    drain_at_cmd(tfd, "ATE0\r\n", resp, sizeof(resp), 800);
    drain_at_cmd(tfd, "AT+CGMR\r\n", resp, sizeof(resp), 1000);

    /* Extract baseband version (e.g. MOLY.LR12A.R2.MP.V66.P18, 2019/10/11 16:56) */
    char ver[PROPERTY_VALUE_MAX];
    ver[0] = '\0';
    const char *scan = resp;
    while (*scan) {
        while (*scan == '\r' || *scan == '\n' || *scan == ' ') scan++;
        if (*scan == '\0') break;
        const char *eol = scan;
        while (*eol && *eol != '\r' && *eol != '\n') eol++;
        size_t l = (size_t)(eol - scan);
        if (l > 0 && !(l == 2 && strncmp(scan, "OK", 2) == 0) &&
            strncmp(scan, "ERROR", 5) != 0 && strncmp(scan, "+", 1) != 0) {
            size_t c = l < sizeof(ver) - 1 ? l : sizeof(ver) - 1;
            memcpy(ver, scan, c);
            ver[c] = '\0';
            break;
        }
        if (strncmp(scan, "+CGMR:", 6) == 0) {
            const char *v = scan + 6;
            while (*v == ' ') v++;
            size_t vl = (size_t)(eol - v);
            size_t c = vl < sizeof(ver) - 1 ? vl : sizeof(ver) - 1;
            memcpy(ver, v, c);
            ver[c] = '\0';
            break;
        }
        scan = eol;
    }
    if (ver[0] != '\0') {
        property_set("gsm.version.baseband", ver);
        ALOGI("Detected baseband: %s", ver);
    } else {
        ALOGW("AT+CGMR returned no parseable baseband: '%s'", resp);
    }

    drain_at_cmd(tfd, "AT+EBOOT=1\r\n", resp, sizeof(resp), 1000);
    ALOGI("AT+EBOOT=1 -> %s", resp[0] ? resp : "(empty)");
    drain_at_cmd(tfd, "AT+ECSQ=1\r\n", resp, sizeof(resp), 1000);
    ALOGI("AT+ECSQ=1 -> %s", resp[0] ? resp : "(empty)");
    /*
     * Leave AT+EFUN=1 to rild/com.android.phone's RIL_REQUEST_RADIO_POWER(1)
     * (translated AT+CFUN=1 -> AT+EFUN=1) so rild starts cleanly in RADIO_OFF
     * and GET_IMEI executes in RADIO_ON without a RADIO_POWER off bounce.
     */

    int ptmx = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    if (ptmx < 0) {
        ALOGE("open /dev/ptmx failed: %d (%s)", errno, strerror(errno));
        close(tfd);
        return;
    }
    int unlock = 0;
    if (ioctl(ptmx, TIOCSPTLCK, &unlock) < 0) {
        ALOGE("TIOCSPTLCK failed: %d (%s)", errno, strerror(errno));
        close(ptmx);
        close(tfd);
        return;
    }
    unsigned int ptn = 0;
    if (ioctl(ptmx, TIOCGPTN, &ptn) < 0) {
        ALOGE("TIOCGPTN failed: %d (%s)", errno, strerror(errno));
        close(ptmx);
        close(tfd);
        return;
    }
    char slave_path[64];
    snprintf(slave_path, sizeof(slave_path), "/dev/pts/%u", ptn);

    int sfd = open(slave_path, O_RDWR | O_NOCTTY);
    if (sfd >= 0) {
        struct termios tio;
        if (tcgetattr(sfd, &tio) == 0) {
            tio.c_iflag = 0;
            tio.c_oflag = 0;
            tio.c_lflag = 0;
            tio.c_cflag = CS8 | CREAD | CLOCAL;
            tio.c_cc[VMIN] = 1;
            tio.c_cc[VTIME] = 0;
            tcsetattr(sfd, TCSANOW, &tio);
        }
        fchmod(sfd, 0660);
        fchown(sfd, 1001, 1001); /* radio:radio */
        close(sfd);
    } else {
        chmod(slave_path, 0660);
        chown(slave_path, 1001, 1001);
    }

    mkdir("/dev/radio", 0755);
    chown("/dev/radio", 1001, 1001);
    unlink("/dev/radio/at0");
    if (symlink(slave_path, "/dev/radio/at0") < 0) {
        ALOGE("symlink %s -> /dev/radio/at0 failed: %d (%s)",
              slave_path, errno, strerror(errno));
        close(ptmx);
        close(tfd);
        return;
    }

    g_tty_fd = tfd;
    g_ptmx_fd = ptmx;
    g_at_bridge_started = 1;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t at_tid;
    if (pthread_create(&at_tid, &attr, at_bridge_thread_fn, NULL) != 0) {
        ALOGE("pthread_create at_bridge failed");
        g_at_bridge_started = 0;
    }
    pthread_attr_destroy(&attr);
    ALOGI("Created AT PTY bridge /dev/radio/at0 -> %s", slave_path);
}

int main(void) {
    /* Kernel ccci_fsm_ioctl.c checks strncmp(current->comm, "ccci_mdinit", 11) == 0 */
    prctl(PR_SET_NAME, "ccci_mdinit", 0, 0, 0);
    ALOGI("BackDroid ccci_mdinit starting (read-only-safe overlay -> /data/nvram_overlay)");

    mkdir_p("/data/nvram_overlay/nvdata/md", 0770);
    mkdir_p("/data/nvram_overlay/protect_f/md", 0770);
    mkdir_p("/data/nvram_overlay/protect_s/md", 0770);

    pthread_t fs_tid, rpc_tid;
    if (pthread_create(&fs_tid, NULL, fs_thread_fn, NULL) != 0) {
        ALOGE("pthread_create fs failed");
    }
    if (pthread_create(&rpc_tid, NULL, rpc_thread_fn, NULL) != 0) {
        ALOGE("pthread_create rpc failed");
    }

    usleep(200000);

    int ctl = open("/dev/ccci_ioctl0", O_RDWR);
    if (ctl < 0) {
        ALOGE("open /dev/ccci_ioctl0 failed: %d (%s)", errno, strerror(errno));
        return 1;
    }

    unsigned int boot_mode = MD_BOOT_MODE_NORMAL;
    int r = ioctl(ctl, CCCI_IOC_SET_MD_BOOT_MODE, &boot_mode);
    ALOGI("CCCI_IOC_SET_MD_BOOT_MODE(NORMAL) -> %d (errno=%d)", r, r < 0 ? errno : 0);

    unsigned int boot_data[16];
    memset(boot_data, 0, sizeof(boot_data));
    boot_data[0] = 0;                   /* MD_CFG_MDLOG_MODE */
    boot_data[1] = 0;                   /* MD_CFG_SBP_CODE */
    boot_data[2] = MD_DBG_DUMP_INVALID; /* MD_CFG_DUMP_FLAG */
    r = ioctl(ctl, CCCI_IOC_SET_BOOT_DATA, boot_data);
    ALOGI("CCCI_IOC_SET_BOOT_DATA -> %d (errno=%d)", r, r < 0 ? errno : 0);

    unsigned int state = 0xFF;
    r = ioctl(ctl, CCCI_IOC_GET_MD_STATE, &state);
    ALOGI("initial MD state -> ret=%d state=%u", r, state);

    init_ccb_users();

    r = ioctl(ctl, CCCI_IOC_DO_START_MD, 0);
    ALOGI("CCCI_IOC_DO_START_MD -> %d (errno=%d)", r, r < 0 ? errno : 0);

    unsigned int prev_state = 0xFE;
    for (;;) {
        unsigned int cur = 0xFF;
        if (ioctl(ctl, CCCI_IOC_GET_MD_STATE, &cur) == 0 && cur != prev_state) {
            ALOGI("MD state transition: %u -> %u", prev_state, cur);
            prev_state = cur;
            if (cur == 2) {
                ALOGI("MT6761 modem MD1 reached READY state!");
                init_modem_at_and_bridge();
                property_set("vendor.mtk.md1.status", "ready");
            }
        }
        sleep(1);
    }

    close(ctl);
    return 0;
}
