/* SPDX-License-Identifier: MIT
 * Texture binding follows Nouveau nvc0_accel.c. Copyright 2008 Ben Skeggs. See COPYING.NOUVEAU.
 * Field definitions from NVIDIA open-gpu-doc classes/3d/clb197tex.h.
 * Copyright (c) 2001-2010 NVIDIA CORPORATION & AFFILIATES. See COPYING.NVIDIA.
 */
#include "gm206_texture.h"

static void initTexture(const struct Gm206Texture* t, uint32_t components, uint32_t alpha,
    struct Gm206TextureDescriptor* descriptor)
{
    // The compressed RGB variant returns one for alpha even in transparent blocks.
    const uint32_t format = components | (2u << 7) | (2u << 10) | (2u << 13) | (2u << 16);
    const uint32_t swizzle = (2u << 19) | (3u << 22) | (4u << 25) | (alpha << 28);

    *descriptor = (struct Gm206TextureDescriptor){
        .image = {
            format | swizzle, (uint32_t)t->address,
            (2u << 21) | (uint32_t)(t->address >> 32),
            (1u << 16) | (t->pitch >> 5),
            (7u << 29) | (7u << 23) | (t->width - 1u),
            (1u << 31) | (t->height - 1u),
        },
        .sampler = {
            (t->clamp_s ? 2u : 0u) | (t->clamp_t ? 2u << 3 : 0u),
            (t->mag_linear ? 2u : 1u) | ((t->min_linear ? 2u : 1u) << 4) | (1u << 6),
        },
    };
}

bool describeGm206Texture(const struct Gm206Texture* t, struct Gm206TextureDescriptor* descriptor)
{
    const uint64_t limit = UINT64_C(1) << 40;
    if (!t || !descriptor || !t->width || !t->height || t->width > 16384 || t->height > 16384 ||
        (t->address & 31) || t->address >= limit || (t->pitch & 31) || (t->pitch >> 21) ||
        t->pitch < (uint32_t)t->width * 4 || t->bytes > limit - t->address ||
        (uint64_t)t->pitch * t->height > t->bytes) {
        return false;
    }

    initTexture(t, 8, 5, descriptor);
    return true;
}

bool layoutGm206MipChain(unsigned format, unsigned width, unsigned height, unsigned levels, struct Gm206MipLayout* layout)
{
    if (!layout || !width || !height || width > 16384 || height > 16384 ||
        !levels || levels > 15 || !((width | height) >> (levels - 1))) {
        return false;
    }

    if (format != GM206_RGBA8 && format != GM206_DEPTH16 && (format < GM206_DXT1_RGB || format > GM206_DXT5_RGBA)) {
        return false;
    }

    bool compressed = format >= GM206_DXT1_RGB;
    unsigned bytes = format == GM206_DEPTH16 ? 2 : 4;
    if (compressed) {
        bytes = format <= GM206_DXT1_RGBA ? 8 : 16;
    }
    layout->format = format;
    layout->count = levels;
    layout->bytes = 0;
    for (unsigned i = 0; i < levels; ++i) {
        // A 2D tile contains a single 64-byte by 8-row GOB at every level.
        unsigned row_bytes = (compressed ? (width + 3) >> 2 : width) * bytes;
        unsigned rows = compressed ? (height + 3) >> 2 : height;
        unsigned pitch = (row_bytes + 63) & ~63u;
        layout->levels[i] = (struct Gm206MipLevel){layout->bytes, pitch, row_bytes, width, height, rows};
        layout->bytes += pitch * ((rows + 7) & ~7u);

        if (width > 1) {
            width >>= 1;
        }
        if (height > 1) {
            height >>= 1;
        }
    }
    return true;
}

bool describeGm206MipChain(unsigned format, const struct Gm206Texture* t, unsigned levels, bool blend_levels,
    struct Gm206TextureDescriptor* descriptor)
{
    struct Gm206MipLayout layout;
    const uint64_t limit = UINT64_C(1) << 40;
    if (!t || !descriptor || !layoutGm206MipChain(format, t->width, t->height, levels, &layout) ||
        (t->address & 511) || t->bytes < layout.bytes || t->pitch != layout.levels[0].pitch ||
        t->address >= limit || t->bytes > limit - t->address) {
        return false;
    }

    uint32_t components = 8; // A8B8G8R8
    if (format == GM206_DEPTH16) {
        components = 0x3a;
    } else if (format == GM206_DXT1_RGB || format == GM206_DXT1_RGBA) {
        components = 0x24;
    } else if (format == GM206_DXT3_RGBA) {
        components = 0x25;
    } else if (format == GM206_DXT5_RGBA) {
        components = 0x26;
    }
    initTexture(t, components, format == GM206_DXT1_RGB ? 7 : 5, descriptor);

    if (format == GM206_DEPTH16) {
        // GLES depth textures sample as luminance with opaque alpha.
        descriptor->image[0] = (descriptor->image[0] & ((1u << 19) - 1)) |
            (2u << 19) | (2u << 22) | (2u << 25) | (7u << 28);
    }

    unsigned last = layout.count - 1;
    descriptor->image[2] = (3u << 21) | (uint32_t)(t->address >> 32);
    descriptor->image[3] = (last << 28) | (1u << 16);
    descriptor->image[4] = (7u << 29) | (1u << 23) | (t->width - 1u);
    descriptor->image[7] = last << 4;
    descriptor->sampler[1] = (descriptor->sampler[1] & ~(3u << 6)) | ((blend_levels ? 3u : 2u) << 6);
    descriptor->sampler[2] = last << 20; // 8 fractional bits, field starts at bit 12.
    return true;
}

bool describeGm206CubeMap(unsigned format, const struct Gm206Texture* t, unsigned levels, bool mip_filter, bool blend_levels,
    struct Gm206TextureDescriptor* descriptor)
{
    if (!t || t->width != t->height) {
        return false;
    }

    // The full mip chain determines the hardware stride between consecutive faces.
    struct Gm206Texture face = *t;
    face.bytes /= 6;
    if (t->address >= (UINT64_C(1) << 40) || t->bytes > (UINT64_C(1) << 40) - t->address ||
        !describeGm206MipChain(format, &face, levels, blend_levels, descriptor)) {
        return false;
    }

    descriptor->image[4] = (7u << 29) | (3u << 23) | (t->width - 1u);
    descriptor->sampler[0] = 2u | (2u << 3) | (2u << 6);
    descriptor->sampler[1] |= 3u << 8; // CUBEMAP_INTERFACE_FILTERING_AUTO_CROSS_SEAM
    if (!mip_filter) {
        descriptor->sampler[2] = 0;
    }
    return true;
}

// Assembled from src/shaders/gm206_texture.vp, gm206_texture.fp and gm206_multitexture.fp.
static const uint32_t textureVertex[] = {
    0x02000461, 0x00000000, 0x00000000, 0x00000000, 0x000ff000, 0x00000000,
    0x00000fff, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00fff000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0xe4200701, 0x001d0400, 0x0807ff00, 0xefd9ff80,
    0x0907ff04, 0xefd9ff80, 0x0a07ff08, 0xefd9ff80, 0x3c2008e1, 0x008b8402,
    0x0707ff00, 0xeff1ff80, 0x0807ff04, 0xeff1ff80, 0x0907ff08, 0xeff1ff80,
    0xfc003fe0, 0x001f8000, 0x0007000f, 0xe3000000, 0x00070f00, 0x50b00000,
    0x00070f00, 0x50b00000,
};

static const uint32_t oneTextureFragment[] = {
    0x00001462, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x80000000,
    0x00000aaa, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x0000000f, 0x00000000, 0xe5e0070f, 0x005c0401, 0xcff7ff0c, 0xe003ff87,
    0x00470c0d, 0x50800000, 0x00d7ff00, 0xe043ff88, 0xe8200721, 0x001d8400,
    0x40d7ff01, 0xe043ff88, 0x80d7ff02, 0xe043ff88, 0xc0d7ff03, 0xe043ff88,
    0xe4200f01, 0x01fe8402, 0x00d7ff04, 0xe043ff89, 0x40d7ff05, 0xe043ff89,
    0xaff70404, 0xc03a0007, 0xfc2007e1, 0x001f8420, 0x34070000, 0xf0f00000,
    0x00470000, 0x5c681000, 0x00570101, 0x5c681000, 0xfcc007e1, 0x001f8400,
    0x00670202, 0x5c681000, 0x00770303, 0x5c681000, 0x0007000f, 0xe3000000,
};

static const uint32_t twoTextureFragment[] = {
    0x00001462, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x80000000,
    0x0000aaaa, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x0000000f, 0x00000000, 0xe5e0070f, 0x005c0401, 0xcff7ff0c, 0xe003ff87,
    0x00470c0d, 0x50800000, 0x00d7ff00, 0xe043ff88, 0xe8200721, 0x001d8400,
    0x40d7ff01, 0xe043ff88, 0x80d7ff02, 0xe043ff88, 0xc0d7ff03, 0xe043ff88,
    0xe4200f01, 0x009d0402, 0x00d7ff04, 0xe043ff89, 0x40d7ff05, 0xe043ff89,
    0x80d7ff08, 0xe043ff89, 0xf0204761, 0x01fe840f, 0xc0d7ff09, 0xe043ff89,
    0xaff70404, 0xc03a0007, 0xaff70808, 0xc03a0017, 0xfc2007e1, 0x001f8430,
    0x34070000, 0xf0f00000, 0x00470000, 0x5c681000, 0x00570101, 0x5c681000,
    0xfcc007e1, 0x001f8400, 0x00670202, 0x5c681000, 0x00770303, 0x5c681000,
    0x00870000, 0x5c681000, 0xfc2007e1, 0x001f9800, 0x00970101, 0x5c681000,
    0x00a70202, 0x5c681000, 0x00b70303, 0x5c681000, 0xfc0007e1, 0x001f8000,
    0x0007000f, 0xe3000000, 0x00070f00, 0x50b00000, 0x00070f00, 0x50b00000,
};


// The first scheduled instruction follows an 80-byte header and is 128-byte aligned.
enum { TEXTURE_VERTEX = 0x30, ONE_TEXTURE = 0x130, TWO_TEXTURES = 0x330 };

static void uploadProgram(const struct Gm206Memory* mem, uint32_t offset, const uint32_t* program, unsigned words)
{
    for (unsigned i = 0; i < words; ++i) {
        mem->write32(mem->bar1.context, offset + 4 * i, program[i]);
    }
}

bool uploadGm206TexturePrograms(const struct Gm206Memory* mem, uint32_t offset)
{
    if (!mem || !mem->write32 || (offset & 255) ||
        (uint64_t)offset + TWO_TEXTURES + sizeof(twoTextureFragment) > mem->bar1.size) {
        return false;
    }

    uploadProgram(mem, offset + TEXTURE_VERTEX, textureVertex, sizeof(textureVertex) / sizeof(*textureVertex));
    uploadProgram(mem, offset + ONE_TEXTURE, oneTextureFragment, sizeof(oneTextureFragment) / sizeof(*oneTextureFragment));
    uploadProgram(mem, offset + TWO_TEXTURES, twoTextureFragment, sizeof(twoTextureFragment) / sizeof(*twoTextureFragment));
    return true;
}

static uint32_t method(unsigned address, unsigned count)
{
    return 0x20000000u | (count << 16) | (address >> 2);
}

size_t encodeGm206TexturedInput(const struct Gm206TextureBindings* b, uint64_t programs,
    uint64_t vertices, unsigned count, uint32_t* words, size_t capacity)
{
    const uint64_t limit = UINT64_C(1) << 40;
    uint64_t vertex_bytes = (uint64_t)count * 36;
    if (!b || !words || !count || count % 3 || (b->units != 1 && b->units != 2) ||
        (b->images & 511) || b->images > limit - 512 ||
        (b->samplers & 511) || b->samplers > limit - 512 ||
        (b->handles & 255) || b->handles > limit - 256 ||
        (programs & 255) || programs > limit - TWO_TEXTURES - sizeof(twoTextureFragment) ||
        (vertices & 3) || vertices >= limit || vertex_bytes > limit - vertices) {
        return 0;
    }

    uint64_t last = vertices + vertex_bytes - 1;
    const uint32_t packet[] = {
        method(0x0f10, 1), 1,
        method(0x1574, 3), (uint32_t)(b->images >> 32), (uint32_t)b->images, 15,
        method(0x155c, 3), (uint32_t)(b->samplers >> 32), (uint32_t)b->samplers, 15,
        method(0x1234, 1), 1,
        // Fragment constant buffer 1 contains the linked texture and sampler indices.
        method(0x2380, 6), 256, (uint32_t)(b->handles >> 32), (uint32_t)b->handles, 0, 0, 1,
        method(0x2490, 1), 0x11, method(0x2608, 1), 1,
        method(0x1330, 1), 0, method(0x1334, 1), 0, method(0x1338, 1), 0,
        method(0x1608, 2), (uint32_t)(programs >> 32), (uint32_t)programs, method(0x021c, 1), 0x1011,
        method(0x2040, 4), 0x11, TEXTURE_VERTEX, 0, 12,
        method(0x2140, 4), 0x51, b->units == 1 ? ONE_TEXTURE : TWO_TEXTURES, 0, 16,
        method(0x1160, 3), 0x38200000, 0x11400800, 0x38200a00,
        method(0x1c00, 3), 0x1024, (uint32_t)(vertices >> 32), (uint32_t)vertices,
        method(0x1f00, 2), (uint32_t)(last >> 32), (uint32_t)last,
    };
    size_t length = sizeof(packet) / sizeof(*packet);
    if (length > capacity) {
        return 0;
    }
    for (size_t i = 0; i < length; ++i) {
        words[i] = packet[i];
    }
    return length;
}
