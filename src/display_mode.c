/* SPDX-License-Identifier: MIT */
/*
 * Copyright 2012, 2018 Red Hat Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Adapted from Nouveau dispnv50/{core507d,head,head907d,sor907d}.c, nvkm/core/ramht.c
 * and nvkm/engine/dma/usergf119.c in AROS
 * 3793aefc6f2d8498b9629eec852e1613cf69f21f. See SOURCES.md.
 */
#include "display_mode.h"
#include "gm206.h"

static void putWord(uint8_t** buffer, uint32_t word)
{
    uint8_t* p = *buffer;
    p[0] = word;
    p[1] = word >> 8;
    p[2] = word >> 16;
    p[3] = word >> 24;
    *buffer += 4;
}

static void putMethod(uint8_t** buffer, uint32_t method, unsigned count)
{
    putWord(buffer, (count << 18) | method);
}

static bool validAxis(uint32_t active, uint32_t sync_start, uint32_t sync_end, uint32_t total)
{
    return active && active <= sync_start && sync_start < sync_end && sync_end <= total && total <= UINT16_MAX;
}

bool encodeGm206Mode(unsigned head, const struct NvidiaMode* mode, void* buffer, size_t size)
{
    if (!mode || !buffer || size < GM206_MODE_COMMAND_BYTES || head >= NVIDIA_MAX_HEADS || !mode->pixel_clock_hz ||
        mode->pixel_clock_hz == UINT32_MAX ||
        !validAxis(mode->width, mode->hsync_start, mode->hsync_end, mode->htotal) ||
        !validAxis(mode->height, mode->vsync_start, mode->vsync_end, mode->vtotal)) {
        return false;
    }
    uint32_t depth;
    switch (mode->output_depth) {
        case 18:
            depth = 2;
            break;
        case 24:
            depth = 5;
            break;
        case 30:
            depth = 6;
            break;
        default:
            return false;
    }
    uint32_t offset = head * 0x300;
    // NVIDIA's raster origin is one pixel/line into the sync pulse, not the
    // first visible pixel. Keep the exact clock; do not synthesize a refresh.
    uint32_t hblank_end = mode->htotal - mode->hsync_start - 1;
    uint32_t vblank_end = mode->vtotal - mode->vsync_start - 1;
    uint8_t* p = buffer;
    putMethod(&p, 0x0410 + offset, 6);
    putWord(&p, 0);
    putWord(&p, (mode->vtotal << 16) | mode->htotal);
    putWord(&p, ((mode->vsync_end - mode->vsync_start - 1) << 16) | (mode->hsync_end - mode->hsync_start - 1));
    putWord(&p, (vblank_end << 16) | hblank_end);
    putWord(&p, ((vblank_end + mode->height) << 16) | (hblank_end + mode->width));
    putWord(&p, 1); // Progressive second-field blanking: start 1, end 0.
    putMethod(&p, 0x042c + offset, 2);
    putWord(&p, 0);
    putWord(&p, 0xffffff00);
    putMethod(&p, 0x0450 + offset, 3);
    putWord(&p, mode->pixel_clock_hz);
    putWord(&p, 0x00200000);
    putWord(&p, mode->pixel_clock_hz);

    uint32_t dimensions = (mode->height << 16) | mode->width;
    putMethod(&p, 0x0494 + offset, 1);
    putWord(&p, 0);
    putMethod(&p, 0x04b8 + offset, 1);
    putWord(&p, dimensions);
    putMethod(&p, 0x04c0 + offset, 3);
    putWord(&p, dimensions);
    putWord(&p, dimensions);
    putWord(&p, dimensions);

    putMethod(&p, 0x0404 + offset, 2);
    putWord(&p, 1 | (depth << 6) | ((uint32_t)mode->negative_vsync << 4) | ((uint32_t)mode->negative_hsync << 3));
    putWord(&p, 0x31ec6000 | (head << 25));
    return true;
}

bool encodeGm206Scanout(unsigned head, uint32_t dma_handle, const struct Gm206Surface* surface,
    struct Gm206Rect viewport, void* buffer, size_t size)
{
    if (head >= NVIDIA_MAX_HEADS || !dma_handle || !surface || !buffer || size < GM206_SURFACE_COMMAND_BYTES) {
        return false;
    }

    unsigned bytes;
    switch (surface->format) {
        case GM206_I8:
            bytes = 1;
            break;
        case GM206_R5G6B5:
            bytes = 2;
            break;
        case GM206_A8R8G8B8:
            bytes = 4;
            break;
        default:
            return false;
    }

    if (!viewport.width || !viewport.height || viewport.x > 0x7fff || viewport.y > 0x7fff ||
        (uint32_t)viewport.x + viewport.width > surface->width ||
        (uint32_t)viewport.y + viewport.height > surface->height) {
        return false;
    }

    uint32_t row = surface->width * bytes;
    // GM206 rejects odd SET_OFFSET words. Its pitch still uses 256-byte units.
    if ((surface->address & 511) || (surface->address >> 8) > UINT32_MAX || (surface->pitch & 255) ||
        surface->pitch < row || surface->pitch > 0x1fff00) {
        return false;
    }

    uint64_t extent = (uint64_t)(surface->height - 1) * surface->pitch + row;
    if (extent > surface->bytes || extent > (UINT64_C(1) << 40) - surface->address) {
        return false;
    }

    uint32_t offset = head * 0x300;
    uint8_t* p = buffer;
    putMethod(&p, 0x0460 + offset, 1);
    putWord(&p, surface->address >> 8);
    putMethod(&p, 0x0468 + offset, 4);
    putWord(&p, ((uint32_t)surface->height << 16) | surface->width);
    putWord(&p, (1u << 24) | surface->pitch);
    putWord(&p, surface->format << 8);
    putWord(&p, dma_handle);
    putMethod(&p, 0x04b0 + offset, 1);
    putWord(&p, ((uint32_t)viewport.y << 16) | viewport.x);
    return true;
}

bool encodeGm206DisplayInstance(uint64_t vram_start, uint64_t vram_bytes, void* buffer, size_t size)
{
    const uint64_t limit = UINT64_C(1) << 40;
    if (!buffer || size < GM206_DISPLAY_INSTANCE_BYTES || !vram_bytes || ((vram_start | vram_bytes) & 4095) ||
        vram_start >= limit || vram_bytes > limit - vram_start) {
        return false;
    }

    // The core channel is channel zero. Handle 1 hashes to the second of 512
    // eight-byte entries. Object pointers are relative to the instance block.
    uint8_t* p = buffer;
    for (unsigned i = 0; i < 4096; ++i) {
        p[i] = 0;
    }
    p += GM206_SCANOUT_HANDLE * 8;
    putWord(&p, GM206_SCANOUT_HANDLE);
    putWord(&p, (4096u << 9) | 1);

    p = (uint8_t*)buffer + 4096;
    putWord(&p, 0x49); // Pitched VRAM, small pages.
    putWord(&p, vram_start >> 8);
    putWord(&p, (vram_start + vram_bytes - 1) >> 8);
    putWord(&p, 0);
    putWord(&p, 0);
    putWord(&p, 0);
    return true;
}

bool encodeGm206TmdsOutput(unsigned sor, unsigned head, unsigned tx_link, bool enabled, void* buffer, size_t size)
{
    if (sor >= GM206_MAX_SORS || head >= NVIDIA_MAX_HEADS || (tx_link != 1 && tx_link != 2) ||
        !buffer || size < GM206_SOR_COMMAND_BYTES) {
        return false;
    }

    uint8_t* p = buffer;
    putMethod(&p, 0x0200 + 0x20 * sor, 1);
    putWord(&p, enabled ? (tx_link << 8) | (1u << head) : 0);
    return true;
}

bool encodeGm206Update(uint32_t dma_handle, unsigned offset, void* buffer, size_t size)
{
    if (!dma_handle || (offset & 3) || offset > 0xffc || !buffer || size < GM206_UPDATE_COMMAND_BYTES) {
        return false;
    }

    uint8_t* p = buffer;
    putMethod(&p, 0x0088, 1);
    putWord(&p, dma_handle);
    putMethod(&p, 0x0084, 1);
    putWord(&p, 0x80000000 | offset);
    putMethod(&p, 0x0080, 2);
    putWord(&p, 0); // No base or overlay channel interlock.
    putWord(&p, 0); // Disarm notification for subsequent updates.
    return true;
}
