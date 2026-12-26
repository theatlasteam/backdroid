/*
 * Copyright (C) 2008 The Android Open Source Project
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
 * BackDroid bare-metal /dev/graphics/fb0 framebuffer backend:
 *  - Opens /dev/graphics/fb0 with fallback to /dev/fb0
 *  - Dynamically detects BGRA_8888 / RGBA_8888 / RGBX_8888 / RGB_565 from
 *    vinfo.{bits_per_pixel,red,green,blue,transp}.offset (never forces 16bpp)
 *  - Uses finfo.line_length for stride and pan offsets (supports MediaTek
 *    32-px alignment e.g. xres=720, line_length=2944, stride=736)
 *  - Requests double buffering only when yres_virtual < 2 * yres; accepts
 *    1x, 2x, or 3x virtual heights gracefully (clamped to MAX_FB_BUFFERS)
 *  - Always invokes FBIOPAN_DISPLAY in fb_post (even when yoffset == 0) so
 *    virtiodrmfb and mtkfb flush page-0/single-buffered updates immediately
 */

#include <sys/mman.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <linux/fb.h>

#include <cutils/log.h>
#include <hardware/hardware.h>
#include <hardware/gralloc.h>

#include "gralloc_priv.h"
#include "gr.h"

/*****************************************************************************/

#define MIN_FB_BUFFERS 2
#define MAX_FB_BUFFERS 3

enum {
    PAGE_FLIP = 0x00000001,
    LOCKED    = 0x00000002
};

struct fb_context_t {
    framebuffer_device_t device;
};

/*****************************************************************************/

int detectFbPixelFormat(const struct fb_var_screeninfo* info)
{
    if (info->bits_per_pixel == 32) {
        if (info->red.offset == 16) {
            return HAL_PIXEL_FORMAT_BGRA_8888;
        }
        if (info->red.offset == 0) {
            return HAL_PIXEL_FORMAT_RGBA_8888;
        }
        return HAL_PIXEL_FORMAT_RGBX_8888;
    }
    if (info->bits_per_pixel == 16) {
        return HAL_PIXEL_FORMAT_RGB_565;
    }
    ALOGW("Unexpected fb bpp=%u (r=%u:%u g=%u:%u b=%u:%u a=%u:%u), defaulting to RGBA_8888",
          info->bits_per_pixel,
          info->red.offset, info->red.length,
          info->green.offset, info->green.length,
          info->blue.offset, info->blue.length,
          info->transp.offset, info->transp.length);
    return HAL_PIXEL_FORMAT_RGBA_8888;
}

static int panDisplay(private_module_t* m, uint32_t yoffset)
{
    m->info.xoffset = 0;
    m->info.yoffset = yoffset;
    m->info.activate = FB_ACTIVATE_VBL;

    /* Always issue FBIOPAN_DISPLAY even when yoffset == 0 so DRM-backed
     * fbdev (e.g. virtiodrmfb) and display proxies (mtkfb) flush output. */
    if (ioctl(m->framebuffer->fd, FBIOPAN_DISPLAY, &m->info) == 0) {
        return 0;
    }

    int panErr = errno;
    if (panErr == EINVAL || panErr == ENOTTY || panErr == ENOSYS) {
        if (ioctl(m->framebuffer->fd, FBIOPUT_VSCREENINFO, &m->info) == 0) {
            return 0;
        }
        return -errno;
    }
    return -panErr;
}

static int fb_setSwapInterval(struct framebuffer_device_t* dev, int interval)
{
    if (interval < dev->minSwapInterval || interval > dev->maxSwapInterval)
        return -EINVAL;
    return 0;
}

static int fb_post(struct framebuffer_device_t* dev, buffer_handle_t buffer)
{
    if (private_handle_t::validate(buffer) < 0)
        return -EINVAL;

    private_handle_t const* hnd = reinterpret_cast<private_handle_t const*>(buffer);
    private_module_t* m = reinterpret_cast<private_module_t*>(dev->common.module);

    if (!m->framebuffer || m->finfo.line_length == 0)
        return -ENODEV;

    if (hnd->flags & private_handle_t::PRIV_FLAGS_FRAMEBUFFER) {
        const size_t offset = static_cast<size_t>(hnd->offset);
        uint32_t yoffset = static_cast<uint32_t>(offset / m->finfo.line_length);
        int err = panDisplay(m, yoffset);
        if (err < 0) {
            ALOGE("fb_post panDisplay(yoffset=%u) failed: %s", yoffset, strerror(-err));
            return err;
        }
        m->currentBuffer = buffer;
    } else {
        void* fb_vaddr = nullptr;
        void* buffer_vaddr = nullptr;

        if (m->base.lock(&m->base, m->framebuffer,
                         GRALLOC_USAGE_SW_WRITE_RARELY,
                         0, 0, m->info.xres, m->info.yres,
                         &fb_vaddr) != 0) {
            return -EIO;
        }

        if (m->base.lock(&m->base, buffer,
                         GRALLOC_USAGE_SW_READ_RARELY,
                         0, 0, m->info.xres, m->info.yres,
                         &buffer_vaddr) != 0) {
            m->base.unlock(&m->base, m->framebuffer);
            return -EIO;
        }

        const size_t singleFbBytes = static_cast<size_t>(m->finfo.line_length) * m->info.yres;
        const size_t srcBytes = static_cast<size_t>(hnd->size);
        const size_t copyBytes = singleFbBytes < srcBytes ? singleFbBytes : srcBytes;

        pthread_mutex_lock(&m->lock);
        uint32_t slot = (m->numBuffers > 1) ? (m->fbSlot % m->numBuffers) : 0;
        const size_t dstOffset = static_cast<size_t>(slot) * singleFbBytes;
        memcpy(static_cast<uint8_t*>(fb_vaddr) + dstOffset, buffer_vaddr, copyBytes);

        m->base.unlock(&m->base, buffer);
        m->base.unlock(&m->base, m->framebuffer);

        int err = panDisplay(m, slot * m->info.yres);
        if (m->numBuffers > 1) {
            m->fbSlot = (slot + 1) % m->numBuffers;
        }
        pthread_mutex_unlock(&m->lock);
        if (err < 0) {
            ALOGW("fb_post flush panDisplay(yoffset=%u) returned %s",
                  slot * m->info.yres, strerror(-err));
        }
    }

    return 0;
}

/*****************************************************************************/

int mapFrameBufferLocked(struct private_module_t* module)
{
    if (module->framebuffer) {
        return 0;
    }

    char const* const device_template[] = {
        "/dev/graphics/fb%u",
        "/dev/fb%u",
        nullptr
    };

    int fd = -1;
    char name[64];
    for (int i = 0; fd == -1 && device_template[i]; i++) {
        snprintf(name, sizeof(name), device_template[i], 0);
        fd = open(name, O_RDWR, 0);
    }
    if (fd < 0) {
        ALOGE("failed to open framebuffer device: %s", strerror(errno));
        return -errno;
    }

    struct fb_fix_screeninfo finfo;
    if (ioctl(fd, FBIOGET_FSCREENINFO, &finfo) == -1) {
        int err = -errno;
        ALOGE("FBIOGET_FSCREENINFO failed: %s", strerror(-err));
        close(fd);
        return err;
    }

    struct fb_var_screeninfo info;
    if (ioctl(fd, FBIOGET_VSCREENINFO, &info) == -1) {
        int err = -errno;
        ALOGE("FBIOGET_VSCREENINFO failed: %s", strerror(-err));
        close(fd);
        return err;
    }

    if (info.xres == 0 || info.yres == 0 || info.bits_per_pixel == 0) {
        ALOGE("invalid fb dimensions: %ux%u bpp=%u",
              info.xres, info.yres, info.bits_per_pixel);
        close(fd);
        return -EINVAL;
    }

    uint32_t flags = 0;
    /* Only ask the kernel to enlarge yres_virtual when fewer than 2 buffers
     * are already configured. Drivers like mtkfb already expose 3*yres. */
    if (info.yres_virtual < info.yres * MIN_FB_BUFFERS) {
        struct fb_var_screeninfo req = info;
        req.reserved[0] = 0;
        req.reserved[1] = 0;
        req.reserved[2] = 0;
        req.xoffset = 0;
        req.yoffset = 0;
        req.activate = FB_ACTIVATE_NOW;
        req.yres_virtual = info.yres * MIN_FB_BUFFERS;

        if (ioctl(fd, FBIOPUT_VSCREENINFO, &req) == -1) {
            ALOGW("FBIOPUT_VSCREENINFO (yres_virtual=%u) failed (%s); keeping %u",
                  req.yres_virtual, strerror(errno), info.yres_virtual);
        }
        /* Re-read actual hardware state unconditionally. */
        if (ioctl(fd, FBIOGET_VSCREENINFO, &info) == -1) {
            int err = -errno;
            close(fd);
            return err;
        }
    }

    /* Refresh fixed screen info (line_length / smem_len) after mode check. */
    if (ioctl(fd, FBIOGET_FSCREENINFO, &finfo) == -1) {
        int err = -errno;
        close(fd);
        return err;
    }

    if (finfo.line_length == 0 || finfo.smem_len == 0) {
        ALOGE("invalid fb fix info: line_length=%u smem_len=%u",
              finfo.line_length, finfo.smem_len);
        close(fd);
        return -EINVAL;
    }

    uint32_t numBuffers = info.yres_virtual / info.yres;
    if (numBuffers == 0) numBuffers = 1;
    if (numBuffers > MAX_FB_BUFFERS) numBuffers = MAX_FB_BUFFERS;

    /* Clamp numBuffers so line_length * yres * numBuffers never exceeds smem_len. */
    const size_t singleFbBytes = static_cast<size_t>(finfo.line_length) * info.yres;
    while (numBuffers > 1 && singleFbBytes * numBuffers > finfo.smem_len) {
        numBuffers--;
    }

    if (numBuffers >= 2) {
        flags |= PAGE_FLIP;
    } else {
        ALOGW("single-buffered fb0 (yres_virtual=%u, yres=%u, smem_len=%u)",
              info.yres_virtual, info.yres, finfo.smem_len);
    }

    uint64_t refreshQuotient =
        uint64_t(info.upper_margin + info.lower_margin + info.yres) *
        (info.left_margin + info.right_margin + info.xres) *
        info.pixclock;

    int refreshRate = refreshQuotient > 0
        ? static_cast<int>(1000000000000000LLU / refreshQuotient)
        : 0;
    if (refreshRate <= 0) {
        refreshRate = 60 * 1000;
    }

    if (int(info.width) <= 0 || int(info.height) <= 0) {
        info.width  = static_cast<uint32_t>((info.xres * 25.4f) / 160.0f + 0.5f);
        info.height = static_cast<uint32_t>((info.yres * 25.4f) / 160.0f + 0.5f);
    }

    float xdpi = (info.xres * 25.4f) / info.width;
    float ydpi = (info.yres * 25.4f) / info.height;
    float fps  = refreshRate / 1000.0f;

    const int fmt = detectFbPixelFormat(&info);
    const uint32_t bytesPerPixel = info.bits_per_pixel >> 3;
    const uint32_t stridePx = bytesPerPixel ? (finfo.line_length / bytesPerPixel) : info.xres;

    ALOGI("BackDroid fb0 (%s): id=%s %ux%u (virt %ux%u) line_length=%u stride=%u bpp=%u "
          "r=%u:%u g=%u:%u b=%u:%u a=%u:%u fmt=%d numBuffers=%u smem_len=%u fps=%.2f",
          name, finfo.id, info.xres, info.yres,
          info.xres_virtual, info.yres_virtual,
          finfo.line_length, stridePx, info.bits_per_pixel,
          info.red.offset, info.red.length,
          info.green.offset, info.green.length,
          info.blue.offset, info.blue.length,
          info.transp.offset, info.transp.length,
          fmt, numBuffers, finfo.smem_len, fps);

    size_t fbSize = roundUpToPageSize(singleFbBytes * numBuffers);
    if (fbSize > finfo.smem_len) {
        fbSize = finfo.smem_len;
    }

    void* vaddr = mmap(0, fbSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (vaddr == MAP_FAILED) {
        int err = -errno;
        ALOGE("Error mapping framebuffer (%s)", strerror(-err));
        close(fd);
        return err;
    }

    module->flags = flags;
    module->info = info;
    module->finfo = finfo;
    module->xdpi = xdpi;
    module->ydpi = ydpi;
    module->fps = fps;
    module->numBuffers = numBuffers;
    module->bufferMask = 0;
    module->fbSlot = 0;

    module->framebuffer = new private_handle_t(fd, static_cast<int>(fbSize),
                                               private_handle_t::PRIV_FLAGS_FRAMEBUFFER);
    module->framebuffer->base = intptr_t(vaddr);
    module->framebuffer->offset = 0;

    return 0;
}

static int mapFrameBuffer(struct private_module_t* module)
{
    pthread_mutex_lock(&module->lock);
    int err = mapFrameBufferLocked(module);
    pthread_mutex_unlock(&module->lock);
    return err;
}

/*****************************************************************************/

static int fb_close(struct hw_device_t* dev)
{
    fb_context_t* ctx = reinterpret_cast<fb_context_t*>(dev);
    if (ctx) {
        free(ctx);
    }
    return 0;
}

int fb_device_open(hw_module_t const* module, const char* name, hw_device_t** device)
{
    if (!name || strcmp(name, GRALLOC_HARDWARE_FB0) != 0)
        return -EINVAL;

    fb_context_t* dev = reinterpret_cast<fb_context_t*>(calloc(1, sizeof(*dev)));
    if (!dev)
        return -ENOMEM;

    dev->device.common.tag = HARDWARE_DEVICE_TAG;
    dev->device.common.version = 0;
    dev->device.common.module = const_cast<hw_module_t*>(module);
    dev->device.common.close = fb_close;
    dev->device.setSwapInterval = fb_setSwapInterval;
    dev->device.post = fb_post;
    dev->device.setUpdateRect = nullptr;

    private_module_t* m = reinterpret_cast<private_module_t*>(const_cast<hw_module_t*>(module));
    int status = mapFrameBuffer(m);
    if (status < 0) {
        free(dev);
        return status;
    }

    const uint32_t bytesPerPixel = m->info.bits_per_pixel >> 3;
    const int stride = bytesPerPixel ? static_cast<int>(m->finfo.line_length / bytesPerPixel)
                                     : static_cast<int>(m->info.xres);
    const int format = detectFbPixelFormat(&m->info);

    const_cast<uint32_t&>(dev->device.flags) = 0;
    const_cast<uint32_t&>(dev->device.width) = m->info.xres;
    const_cast<uint32_t&>(dev->device.height) = m->info.yres;
    const_cast<int&>(dev->device.stride) = stride;
    const_cast<int&>(dev->device.format) = format;
    const_cast<float&>(dev->device.xdpi) = m->xdpi;
    const_cast<float&>(dev->device.ydpi) = m->ydpi;
    const_cast<float&>(dev->device.fps) = m->fps;
    const_cast<int&>(dev->device.minSwapInterval) = 0;
    const_cast<int&>(dev->device.maxSwapInterval) = 1;

    *device = &dev->device.common;
    return 0;
}
