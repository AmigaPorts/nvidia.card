/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "gm206_vm.h"
#include <stddef.h>

struct Gm206Texture {
    uint64_t address, bytes;
    uint32_t pitch;
    uint16_t width, height;
    bool clamp_s, clamp_t, min_linear, mag_linear;
};

struct Gm206TextureDescriptor {
    uint32_t image[8], sampler[8];
};

bool describeGm206Texture(const struct Gm206Texture* texture, struct Gm206TextureDescriptor* descriptor);

enum Gm206TextureFormat {
    GM206_DEPTH16 = 0x81a5,
    GM206_RGBA8 = 0x8058,
    GM206_DXT1_RGB = 0x83f0,
    GM206_DXT1_RGBA = 0x83f1,
    GM206_DXT3_RGBA = 0x83f2,
    GM206_DXT5_RGBA = 0x83f3,
};

struct Gm206MipLevel {
    uint32_t offset, pitch, row_bytes;
    uint16_t width, height, rows;
};

struct Gm206MipLayout {
    struct Gm206MipLevel levels[15];
    uint32_t bytes;
    unsigned count;
    unsigned format;
};

bool layoutGm206MipChain(unsigned format, unsigned width, unsigned height, unsigned levels, struct Gm206MipLayout* layout);
bool describeGm206MipChain(unsigned format, const struct Gm206Texture* texture, unsigned levels, bool blend_levels,
    struct Gm206TextureDescriptor* descriptor);
bool describeGm206CubeMap(unsigned format, const struct Gm206Texture* texture, unsigned levels, bool mip_filter, bool blend_levels,
    struct Gm206TextureDescriptor* descriptor);

// Two 512-byte descriptor pools and a 256-byte constant buffer belong to the
// calling channel. Each active texture occupies 32 bytes in each pool.
struct Gm206TextureBindings {
    uint64_t images, samplers, handles;
    unsigned units;
};

// Reserve 1280 bytes of channel VRAM, aligned to 256 bytes, for all three programs.
bool uploadGm206TexturePrograms(const struct Gm206Memory* mem, uint32_t offset);

// Emits shader and vertex-input setup. Each vertex contains XYZW, RGBA8,
// and two pairs of floating-point texture coordinates, in that order.
size_t encodeGm206TexturedInput(const struct Gm206TextureBindings* bindings, uint64_t programs,
    uint64_t vertices, unsigned count, uint32_t* words, size_t capacity);
