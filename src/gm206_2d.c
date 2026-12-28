/* SPDX-License-Identifier: MIT
 * Copyright (c) 2003-2004, 2007 NVIDIA Corporation. See COPYING.NVIDIA.
 * Copyright 2008 Ben Skeggs. See COPYING.NOUVEAU.
 *
 * Method definitions from NVIDIA open-gpu-doc classes/twod/cl902d.h.
 * Pitch surfaces and drawing follow xf86-video-nouveau 1.0.18 nvc0_exa.c.
 */
#include "private/gm206_2d.h"

enum {
    SET_OBJECT = 0x0000,
    WAIT_FOR_IDLE = 0x0110,
    DST_FORMAT = 0x0200,
    SRC_FORMAT = 0x0230,
    CLIP_ENABLE = 0x0290,
    COLOR_KEY_ENABLE = 0x029c,
    SET_ROP = 0x02a0,
    OPERATION = 0x02ac,
    COPY_DIRECTION = 0x02e0,
    SOLID_MODE = 0x0580,
    SOLID_POINT = 0x0600,
    CORRAL_SIZE = 0x0884,
    COPY_DST_X = 0x08b0,
    CPU_DATA_TYPE = 0x0800,
    CPU_SRC_WIDTH = 0x0838,
    CPU_PIXELS = 0x0860,
    SRCCOPY_AND = 0,
    SRCCOPY = 3,
    ROP = 4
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

bool encodeGm206Invert(const struct Gm206Surface* surface, struct Gm206Rect rect,
    uint32_t* words, size_t capacity)
{
    if (!words || capacity < GM206_2D_INVERT_WORDS ||
        !encodeGm206Fill(surface, rect, surface && surface->format == GM206_A8R8G8B8 ? 0xffffff00u : 0,
            words + 4, capacity - 4)) {
        return false;
    }

    words[0] = method(SET_ROP, 1);
    // Picasso96 leaves alpha unchanged in B8G8R8A8. XOR only the color bits.
    words[1] = surface->format == GM206_A8R8G8B8 ? 0x66 : 0x55;
    words[2] = method(OPERATION, 1);
    words[3] = ROP;
    words[4 + GM206_2D_FILL_WORDS] = method(OPERATION, 1);
    words[5 + GM206_2D_FILL_WORDS] = SRCCOPY;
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

bool encodeGm206RopCopy(const struct Gm206Surface* src, const struct Gm206Surface* dst,
    struct Gm206Rect rect, unsigned dst_x, unsigned dst_y, unsigned minterm, uint32_t* words, size_t capacity)
{
    if (!words || minterm > 15 || capacity < GM206_2D_ROP_COPY_WORDS ||
        !encodeGm206Copy(src, dst, rect, dst_x, dst_y, words + 4, capacity - 4)) {
        return false;
    }

    // Repeat the two-input truth table for both values of the ROP3 pattern bit.
    words[0] = method(SET_ROP, 1);
    words[1] = minterm | (minterm << 4);
    words[2] = method(OPERATION, 1);
    words[3] = ROP;
    words[4 + GM206_2D_COPY_WORDS] = method(OPERATION, 1);
    words[5 + GM206_2D_COPY_WORDS] = SRCCOPY;
    return true;
}

static uint32_t* startMono(const struct Gm206Surface* dst, struct Gm206Rect rect,
    uint32_t fore, uint32_t back, bool opaque, unsigned data_words, uint32_t* words, size_t capacity)
{
    const unsigned setup_words = 30 + (opaque ? 0 : 4);
    if (!words || !validSurface(dst) || !fits(dst, rect.x, rect.y, rect.width, rect.height) ||
        data_words > 0x1fff || capacity < setup_words + data_words) {
        return NULL;
    }

    if (dst->format == GM206_R5G6B5) {
        fore = __builtin_bswap16(fore);
        back = __builtin_bswap16(back);
    } else {
        fore = __builtin_bswap32(fore);
        back = __builtin_bswap32(back);
    }

    uint32_t* p = bindSurface(words, DST_FORMAT, dst);
    if (!opaque) {
        *p++ = method(OPERATION, 1);
        *p++ = SRCCOPY_AND;
    }

    // 902D CPU-drawn indexed pixels: I1, CGA6 (MSB first), wrap each row
    // to a dword, and select the source colors without a CPU color buffer.
    *p++ = method(CPU_DATA_TYPE, 8);
    *p++ = 1; // Indexed data
    *p++ = dst->format;
    *p++ = 0; // One bit per pixel
    *p++ = 0; // CGA6, most significant bit first
    *p++ = 2; // Each row starts at a new dword
    *p++ = back;
    *p++ = fore;
    *p++ = opaque;
    *p++ = method(CPU_SRC_WIDTH, 10);
    *p++ = rect.width;
    *p++ = rect.height;
    *p++ = 0;
    *p++ = 1;
    *p++ = 0;
    *p++ = 1;
    *p++ = 0;
    *p++ = rect.x;
    *p++ = 0;
    *p++ = rect.y;
    *p++ = method(CPU_PIXELS, data_words) | 0x40000000u;

    return p;
}

static size_t finishMono(uint32_t* words, uint32_t* end, bool opaque)
{
    if (!opaque) {
        *end++ = method(OPERATION, 1);
        *end++ = SRCCOPY;
    }

    return end - words;
}

size_t encodeGm206Mono(const struct Gm206Surface* dst, struct Gm206Rect rect,
    const struct Gm206MonoTemplate* mono, uint32_t* words, size_t capacity)
{
    if (!mono || !mono->bits || mono->bit_offset > 15 || !rect.width || !rect.height) {
        return 0;
    }

    unsigned source_bytes = (mono->bit_offset + rect.width + 7) / 8;
    unsigned row_words = (rect.width + 31) / 32;
    uint64_t span = (uint64_t)(rect.height - 1) * mono->pitch + source_bytes;
    if (source_bytes > mono->pitch || span > PTRDIFF_MAX ||
        span - 1 > (uintptr_t)-1 - (uintptr_t)mono->bits) {
        return 0;
    }

    uint32_t* p = startMono(dst, rect, mono->foreground, mono->background, mono->opaque,
        row_words * rect.height, words, capacity);
    if (!p) {
        return 0;
    }

    unsigned skip = mono->bit_offset / 8;
    unsigned shift = mono->bit_offset % 8;
    unsigned row_bytes = (rect.width + 7) / 8;
    for (unsigned y = 0; y < rect.height; ++y) {
        const uint8_t* row = mono->bits + (size_t)y * mono->pitch;
        for (unsigned at = 0; at < row_words; ++at) {
            uint32_t value = 0;
            for (unsigned k = 0; k < 4 && 4 * at + k < row_bytes; ++k) {
                unsigned source = skip + 4 * at + k;
                uint32_t byte = (uint32_t)row[source] << shift;
                if (shift && source + 1 < source_bytes) {
                    byte |= row[source + 1] >> (8 - shift);
                }
                value |= (byte & 255) << (8 * k);
            }
            *p++ = value;
        }
    }

    return finishMono(words, p, mono->opaque);
}

size_t encodeGm206Pattern(const struct Gm206Surface* dst, struct Gm206Rect rect,
    const struct Gm206MonoPattern* pattern, uint32_t* words, size_t capacity)
{
    if (!pattern || !pattern->bits || pattern->height_log2 > 15) {
        return 0;
    }

    unsigned period = 1u << pattern->height_log2;
    if (2 * period - 1 > (uintptr_t)-1 - (uintptr_t)pattern->bits) {
        return 0;
    }

    unsigned row_words = (rect.width + 31) / 32;
    uint32_t* p = startMono(dst, rect, pattern->foreground, pattern->background, pattern->opaque,
        row_words * rect.height, words, capacity);
    if (!p) {
        return 0;
    }

    unsigned shift = pattern->x_offset & 15;
    for (unsigned y = 0; y < rect.height; ++y) {
        const uint8_t* row = pattern->bits + 2 * ((y + pattern->y_offset) & (period - 1));
        uint32_t bits = ((uint32_t)row[0] << 8) | row[1];
        bits = (bits << shift) | (bits >> (16 - shift));
        if (pattern->inverse) {
            bits = ~bits;
        }

        // Two copies of the rotated 16-bit source word produce 32 pixels.
        uint32_t word = __builtin_bswap16((uint16_t)bits);
        word |= word << 16;
        for (unsigned i = 0; i < row_words; ++i) {
            *p++ = word;
        }
    }

    return finishMono(words, p, pattern->opaque);
}
