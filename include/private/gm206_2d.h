/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    GM206_2D_CLASS = 0x902d,
    GM206_2D_SUBCHANNEL = 3,
    GM206_2D_INIT_WORDS = 12,
    GM206_2D_FILL_WORDS = 18,
    GM206_2D_COPY_WORDS = 35
};

enum Gm206PixelFormat {
    GM206_I8 = 0x1e,
    GM206_Z16_UNORM = 0x13,
    GM206_R5G6B5 = 0xe8,
    GM206_A8R8G8B8 = 0xcf,
    GM206_A8B8G8R8 = 0xd5
};

// Linear surface. For drawing, address is a GPU virtual address; for scanout,
// it is a byte offset within the display DMA object. bytes starts at address.
struct Gm206Surface {
    uint64_t address;
    uint64_t bytes;
    uint32_t pitch;
    uint16_t width, height;
    enum Gm206PixelFormat format;
};

struct Gm206Rect {
    uint16_t x, y, width, height;
};

// Output is host-order GPFIFO command words. The caller stores them in little
// endian order and fences completion before returning a bitmap to the CPU.
// Initialize once per channel/context. Invalid requests leave the buffer intact.
bool encodeGm2062dInit(uint32_t* words, size_t capacity);

// pen uses the P96 FillRect calling convention of a big-endian 68k caller.
// These operations implement full-pixel opaque fills and SRCCOPY only.
bool encodeGm206Fill(const struct Gm206Surface* surface, struct Gm206Rect rect, uint32_t pen,
    uint32_t* words, size_t capacity);
#define GM206_2D_INVERT_WORDS (GM206_2D_FILL_WORDS + 6)

bool encodeGm206Invert(const struct Gm206Surface* surface, struct Gm206Rect rect,
    uint32_t* words, size_t capacity);

bool encodeGm206Copy(const struct Gm206Surface* src, const struct Gm206Surface* dst,
    struct Gm206Rect rect, unsigned dst_x, unsigned dst_y, uint32_t* words, size_t capacity);

#define GM206_2D_ROP_COPY_WORDS (GM206_2D_COPY_WORDS + 6)

// The minterm bits are indexed by (source << 1) | destination.
bool encodeGm206RopCopy(const struct Gm206Surface* src, const struct Gm206Surface* dst,
    struct Gm206Rect rect, unsigned dst_x, unsigned dst_y, unsigned minterm, uint32_t* words, size_t capacity);

struct Gm206MonoTemplate {
    const uint8_t* bits;
    unsigned pitch, bit_offset;
    uint32_t foreground, background;
    bool opaque;
};

// Copy a one-bit, MSB-first P96 template. Reject invalid requests before
// touching the command buffer. The caller waits before releasing the bitmap.
size_t encodeGm206Mono(const struct Gm206Surface* dst, struct Gm206Rect rect,
    const struct Gm206MonoTemplate* mono, uint32_t* words, size_t capacity);

struct Gm206MonoPattern {
    const uint8_t* bits;
    unsigned height_log2, x_offset, y_offset;
    uint32_t foreground, background;
    bool opaque, inverse;
};

size_t encodeGm206Pattern(const struct Gm206Surface* dst, struct Gm206Rect rect,
    const struct Gm206MonoPattern* pattern, uint32_t* words, size_t capacity);
