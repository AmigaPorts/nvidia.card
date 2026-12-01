/* SPDX-License-Identifier: MIT
 * Copyright (c) 2003-2004, 2007 NVIDIA Corporation. See COPYING.NVIDIA.
 * Copyright 2008 Ben Skeggs. See COPYING.NOUVEAU.
 *
 * Method definitions from NVIDIA open-gpu-doc classes/twod/cl902d.h.
 * Pitch surfaces and drawing follow xf86-video-nouveau 1.0.18 nvc0_exa.c.
 */
#include "gm206_2d.h"

enum {
    SET_OBJECT = 0x0000,
    WAIT_FOR_IDLE = 0x0110,
    DST_FORMAT = 0x0200,
    SRC_FORMAT = 0x0230,
    CLIP_ENABLE = 0x0290,
    COLOR_KEY_ENABLE = 0x029c,
    OPERATION = 0x02ac,
    COPY_DIRECTION = 0x02e0,
    SOLID_MODE = 0x0580,
    SOLID_POINT = 0x0600,
    CORRAL_SIZE = 0x0884,
    COPY_DST_X = 0x08b0
};

static uint32_t method(unsigned address, unsigned count)
{
    return 0x20000000u | (count << 16) | (GM206_2D_SUBCHANNEL << 13) | (address >> 2);
}

bool encodeGm2062dInit(uint32_t* words, size_t capacity)
{
    if (!words || capacity < GM206_2D_INIT_WORDS) {
        return false;
    }

    *words++ = method(SET_OBJECT, 1);
    *words++ = GM206_2D_CLASS;
    *words++ = method(CLIP_ENABLE, 1);
    *words++ = 0;
    *words++ = method(COLOR_KEY_ENABLE, 1);
    *words++ = 0;
    *words++ = method(OPERATION, 1);
    *words++ = 3; // SRCCOPY
    *words++ = method(CORRAL_SIZE, 3);
    *words++ = 0x3f;
    *words++ = 1; // SET_PIXELS_FROM_MEMORY_SAFE_OVERLAP
    *words = 0; // Center origin, point sampling

    return true;
}

static bool validSurface(const struct Gm206Surface* surface)
{
    if (!surface || (surface->format != GM206_R5G6B5 && surface->format != GM206_A8R8G8B8) ||
        !surface->width || surface->width > 8192 || !surface->height || surface->height > 8192 ||
        (surface->address & 255) || (surface->pitch & 63)) {
        return false;
    }

    unsigned pixel_bytes = surface->format == GM206_R5G6B5 ? 2 : 4;
    uint64_t length = (uint64_t)surface->pitch * surface->height;
    uint64_t address_limit = UINT64_C(1) << 40;

    return surface->pitch >= surface->width * pixel_bytes && length <= surface->bytes &&
        surface->address < address_limit && length <= address_limit - surface->address;
}

static bool fits(const struct Gm206Surface* surface, unsigned x, unsigned y, unsigned width, unsigned height)
{
    return width && height && x <= surface->width && width <= surface->width - x &&
        y <= surface->height && height <= surface->height - y;
}

static uint32_t* bindSurface(uint32_t* words, unsigned address, const struct Gm206Surface* surface)
{
    *words++ = method(address, 2);
    *words++ = surface->format;
    *words++ = 1; // Pitch layout
    *words++ = method(address + 0x14, 5);
    *words++ = surface->pitch;
    *words++ = surface->width;
    *words++ = surface->height;
    *words++ = surface->address >> 32;
    *words++ = (uint32_t)surface->address;

    return words;
}

bool encodeGm206Fill(const struct Gm206Surface* surface, struct Gm206Rect rect, uint32_t pen,
    uint32_t* words, size_t capacity)
{
    if (!words || capacity < GM206_2D_FILL_WORDS || !validSurface(surface) ||
        !fits(surface, rect.x, rect.y, rect.width, rect.height)) {
        return false;
    }

    words = bindSurface(words, DST_FORMAT, surface);

    *words++ = method(SOLID_MODE, 3);
    *words++ = 4; // Rectangles
    *words++ = surface->format;
    *words++ = surface->format == GM206_R5G6B5 ? __builtin_bswap16((uint16_t)pen) : __builtin_bswap32(pen);
    *words++ = method(SOLID_POINT, 4);
    *words++ = rect.x;
    *words++ = rect.y;
    *words++ = rect.x + rect.width;
    *words = rect.y + rect.height;

    return true;
}

bool encodeGm206Copy(const struct Gm206Surface* src, const struct Gm206Surface* dst,
    struct Gm206Rect rect, unsigned dst_x, unsigned dst_y, uint32_t* words, size_t capacity)
{
    if (!words || capacity < GM206_2D_COPY_WORDS || !validSurface(src) || !validSurface(dst) ||
        src->format != dst->format || !fits(src, rect.x, rect.y, rect.width, rect.height) ||
        !fits(dst, dst_x, dst_y, rect.width, rect.height)) {
        return false;
    }

    unsigned direction = 0; // Let the GPU choose for disjoint surfaces.
    if (src->address == dst->address && src->pitch == dst->pitch) {
        // Visit each source pixel before its destination can overwrite it.
        // Bitfields are horizontal [1:0] and vertical [5:4].
        direction = (dst_x > rect.x ? 2u : 1u) | (dst_y > rect.y ? 0x20u : 0x10u);
    } else {
        unsigned pixel_bytes = src->format == GM206_R5G6B5 ? 2 : 4;
        uint64_t src_first = src->address + (uint64_t)rect.y * src->pitch + rect.x * pixel_bytes;
        uint64_t dst_first = dst->address + (uint64_t)dst_y * dst->pitch + dst_x * pixel_bytes;
        uint64_t row_bytes = rect.width * pixel_bytes;
        uint64_t src_end = src_first + (uint64_t)(rect.height - 1) * src->pitch + row_bytes;
        uint64_t dst_end = dst_first + (uint64_t)(rect.height - 1) * dst->pitch + row_bytes;

        // Different views can alias with a different pitch or origin. P96's
        // fallback owns those copies when their touched spans intersect.
        if (src_first < dst_end && dst_first < src_end) {
            return false;
        }
    }

    words = bindSurface(words, DST_FORMAT, dst);
    words = bindSurface(words, SRC_FORMAT, src);

    *words++ = method(WAIT_FOR_IDLE, 1);
    *words++ = 0;
    *words++ = method(COPY_DIRECTION, 1);
    *words++ = direction;
    *words++ = method(COPY_DST_X, 12);
    *words++ = dst_x;
    *words++ = dst_y;
    *words++ = rect.width;
    *words++ = rect.height;
    *words++ = 0; // Horizontal and vertical increments are 1.0 in 32.32.
    *words++ = 1;
    *words++ = 0;
    *words++ = 1;
    *words++ = 0;
    *words++ = rect.x;
    *words++ = 0;
    *words = rect.y; // Writing SrcY0Int starts the copy.

    return true;
}
