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
 */

#include <limits.h>
#include <errno.h>
#include <pthread.h>
#include <unistd.h>
#include <string.h>

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cutils/log.h>
#include <hardware/hardware.h>
#include <hardware/gralloc.h>

#include "gralloc_priv.h"
#include "gr.h"

/*****************************************************************************/

static int gralloc_map(gralloc_module_t const* module,
        buffer_handle_t handle,
        void** vaddr)
{
    (void)module;
    private_handle_t* hnd = const_cast<private_handle_t*>(
            reinterpret_cast<private_handle_t const*>(handle));

    if (!(hnd->flags & private_handle_t::PRIV_FLAGS_FRAMEBUFFER)) {
        size_t size = static_cast<size_t>(hnd->size);
        void* mappedAddress = mmap(0, size,
                PROT_READ | PROT_WRITE, MAP_SHARED, hnd->fd, 0);
        if (mappedAddress == MAP_FAILED) {
            ALOGE("Could not mmap ashmem buffer fd=%d size=%zu: %s",
                  hnd->fd, size, strerror(errno));
            return -errno;
        }
        hnd->base = intptr_t(mappedAddress) + hnd->offset;
    } else if (hnd->base == 0 || hnd->pid != getpid()) {
        /* Framebuffer handle imported into a remote process via Binder:
         * mmap the full page-aligned span covering [offset, offset + size). */
        size_t mapOffset = static_cast<size_t>(hnd->offset) & ~(PAGE_SIZE - 1);
        size_t delta = static_cast<size_t>(hnd->offset) - mapOffset;
        size_t mapSize = roundUpToPageSize(delta + static_cast<size_t>(hnd->size));
        void* mappedAddress = mmap(0, mapSize,
                PROT_READ | PROT_WRITE, MAP_SHARED, hnd->fd,
                static_cast<off_t>(mapOffset));
        if (mappedAddress == MAP_FAILED) {
            ALOGE("Could not mmap fb buffer fd=%d off=%zu size=%zu: %s",
                  hnd->fd, mapOffset, mapSize, strerror(errno));
            return -errno;
        }
        hnd->base = intptr_t(mappedAddress) + static_cast<intptr_t>(delta);
        hnd->pid = getpid();
    }

    *vaddr = reinterpret_cast<void*>(hnd->base);
    return 0;
}

static int gralloc_unmap(gralloc_module_t const* module, buffer_handle_t handle)
{
    (void)module;
    private_handle_t* hnd = const_cast<private_handle_t*>(
            reinterpret_cast<private_handle_t const*>(handle));

    if (!hnd->base) {
        return 0;
    }

    if (!(hnd->flags & private_handle_t::PRIV_FLAGS_FRAMEBUFFER)) {
        void* base = reinterpret_cast<void*>(hnd->base - hnd->offset);
        size_t size = static_cast<size_t>(hnd->size);
        if (munmap(base, size) < 0) {
            ALOGE("Could not unmap ashmem buffer: %s", strerror(errno));
        }
    } else if (hnd->pid == getpid()) {
        size_t mapOffset = static_cast<size_t>(hnd->offset) & ~(PAGE_SIZE - 1);
        size_t delta = static_cast<size_t>(hnd->offset) - mapOffset;
        size_t mapSize = roundUpToPageSize(delta + static_cast<size_t>(hnd->size));
        void* base = reinterpret_cast<void*>(hnd->base - static_cast<intptr_t>(delta));
        private_module_t* m = reinterpret_cast<private_module_t*>(const_cast<gralloc_module_t*>(module));
        /* Never unmap the module's primary framebuffer mapping. */
        if (!m->framebuffer ||
            hnd->base < m->framebuffer->base ||
            hnd->base >= m->framebuffer->base + m->framebuffer->size) {
            if (munmap(base, mapSize) < 0) {
                ALOGE("Could not unmap imported fb buffer: %s", strerror(errno));
            }
        }
    }

    hnd->base = 0;
    return 0;
}

/*****************************************************************************/

int gralloc_register_buffer(gralloc_module_t const* module, buffer_handle_t handle)
{
    if (private_handle_t::validate(handle) < 0)
        return -EINVAL;

    void* vaddr = nullptr;
    return gralloc_map(module, handle, &vaddr);
}

int gralloc_unregister_buffer(gralloc_module_t const* module, buffer_handle_t handle)
{
    if (private_handle_t::validate(handle) < 0)
        return -EINVAL;

    private_handle_t* hnd = const_cast<private_handle_t*>(
            reinterpret_cast<private_handle_t const*>(handle));
    if (hnd->base)
        gralloc_unmap(module, handle);

    return 0;
}

int mapBuffer(gralloc_module_t const* module, private_handle_t* hnd)
{
    void* vaddr = nullptr;
    return gralloc_map(module, hnd, &vaddr);
}

int terminateBuffer(gralloc_module_t const* module, private_handle_t* hnd)
{
    if (hnd->base) {
        gralloc_unmap(module, hnd);
    }
    return 0;
}

int gralloc_lock(gralloc_module_t const* module,
        buffer_handle_t handle, int usage,
        int l, int t, int w, int h,
        void** vaddr)
{
    (void)module; (void)usage; (void)l; (void)t; (void)w; (void)h;

    if (private_handle_t::validate(handle) < 0)
        return -EINVAL;

    private_handle_t* hnd = const_cast<private_handle_t*>(
            reinterpret_cast<private_handle_t const*>(handle));
    if (!hnd->base) {
        void* mapped = nullptr;
        int err = gralloc_map(module, handle, &mapped);
        if (err < 0)
            return err;
    }

    if (vaddr) {
        *vaddr = reinterpret_cast<void*>(hnd->base);
    }
    return 0;
}

int gralloc_unlock(gralloc_module_t const* module, buffer_handle_t handle)
{
    (void)module;
    if (private_handle_t::validate(handle) < 0)
        return -EINVAL;
    return 0;
}
