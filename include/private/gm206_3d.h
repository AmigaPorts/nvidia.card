/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "gm206_2d.h"
#include "gm206_fifo.h"
#include "gm206_grctx.h"
#include "gm206_texture.h"

bool openGm206GrQueue(struct Gm206Queue* queue, struct Gm206Fifo* fifo, const struct Gm206GrContext* ctx);

struct Gm206StencilFace {
    uint16_t func, fail, zfail, zpass;
    uint8_t ref, read_mask, write_mask;
};

struct Gm206IndexBuffer {
    // Little-endian unsigned indices. first and count are in elements.
    uint64_t address, bytes;
    uint32_t first, count;
    // Extrema of the selected elements before applying either base.
    uint32_t min_index, max_index;
    int32_t fetch_base, vertex_id_base;
    unsigned element_bytes;
};

struct Gm206GrState {
    const struct Gm206TextureBindings* textures;
    const uint32_t* program_binding;
    unsigned program_words, program_stride, primitive;
    uint64_t depth;
    uint32_t depth_pitch, depth_value, alpha_ref, offset_factor, offset_units;
    uint32_t blend_color[4];
    uint16_t src_rgb, dst_rgb, src_alpha, dst_alpha, equation_rgb, equation_alpha;
    uint16_t depth_func, alpha_func;
    uint8_t depth_bits, channels;
    bool depth_write, clear_depth, blend, polygon_offset, msaa4;
    struct Gm206StencilFace stencil[2];
    uint16_t front_face, cull_face;
    bool raster_face;
    uint8_t stencil_value;
    bool stencil_test, clear_stencil;
    const struct Gm206IndexBuffer* indices;
    int32_t array_id_base;
};

size_t encodeGm206TiledClear(const struct Gm206Surface* surface, struct Gm206Rect rect,
    const struct Gm206GrState* state, const uint32_t color[4], uint64_t fence,
    uint32_t sequence, uint32_t* words, size_t capacity);
size_t encodeGm206TiledTriangles(const struct Gm206Surface* surface, struct Gm206Rect rect,
    const struct Gm206GrState* state, const uint32_t viewport[6], uint64_t programs,
    uint64_t vertex_data, unsigned vertices, uint64_t fence, uint32_t sequence, uint32_t* words, size_t capacity);
size_t encodeGm206ColorTransfer(const struct Gm206Surface* linear, const struct Gm206Surface* tiled,
    bool store, uint64_t fence, uint32_t sequence, uint32_t* words, size_t capacity);

// Clear one clipped rectangle through Maxwell B's render target. Color
// components are IEEE single-precision words in RGBA order.
size_t encodeGm206GrClear(const struct Gm206Surface* surface, struct Gm206Rect rect,
    const uint32_t color[4], uint64_t fence, uint32_t sequence, uint32_t* words, size_t capacity);

// Upload both scheduled shader programs to 512 bytes of private VRAM.
// Vertex data is 20-byte interleaved clip-space XYZW and normalized RGBA8.
bool uploadGm206ClipPrograms(const struct Gm206Memory* mem, uint32_t offset);
size_t encodeGm206Triangles(const struct Gm206Surface* surface, struct Gm206Rect rect, const uint32_t viewport[6],
    uint64_t programs, uint64_t vertex_data, unsigned vertices, uint64_t fence, uint32_t sequence,
    uint32_t* words, size_t capacity);

// Serializes the resolve behind earlier draws and releases a separate
// completion fence only after the copy engine has flushed its destination.
size_t encodeGm206QueuedStore(const struct Gm206Surface *linear, const struct Gm206Surface *tiled,
    uint64_t drawn, uint64_t copied, uint64_t complete, uint32_t sequence, uint32_t *words, size_t capacity);
size_t encodeGm206Resolve4(const struct Gm206Surface* linear, const struct Gm206Surface* tiled,
    struct Gm206Rect rect, unsigned x, unsigned y, uint64_t fence, uint32_t sequence,
    uint32_t* words, size_t capacity);
size_t encodeGm206QueuedStoreRect(const struct Gm206Surface* linear, const struct Gm206Surface* tiled,
    struct Gm206Rect rect, unsigned x, unsigned y, uint64_t drawn, uint64_t copied, uint64_t complete,
    uint32_t sequence, uint32_t* words, size_t capacity);

enum {
    GM206_INPUT_COPY_WORDS = 17,
    GM206_INPUT_ACQUIRE_WORDS = 5,
    GM206_INPUT_UPLOAD_WORDS = GM206_INPUT_COPY_WORDS + GM206_INPUT_ACQUIRE_WORDS
};

bool encodeGm206InputUpload(uint64_t source, uint64_t dest, uint32_t bytes, uint64_t fence,
    uint32_t sequence, uint32_t* words, size_t capacity);

struct Gm206DrawTarget {
    struct Gm206Surface surface;
    uint64_t depth;
    uint32_t depth_pitch;
    uint8_t depth_bits;
    bool valid, msaa4;
};

struct Gm206DrawBatch {
    uint32_t* words;
    size_t capacity, used;
    uint64_t fence;
    uint32_t sequence;
    bool sealed, raster_active;
    uint16_t legacy_front_face;
    struct Gm206DrawTarget* target;
};

bool appendGm206Clear(struct Gm206DrawBatch* batch, const struct Gm206Surface* surface,
    struct Gm206Rect rect, const struct Gm206GrState* state, const uint32_t color[4]);
bool appendGm206Draw(struct Gm206DrawBatch* batch, const struct Gm206Surface* surface,
    struct Gm206Rect rect, const struct Gm206GrState* state, const uint32_t viewport[6],
    uint64_t programs, uint64_t vertices, unsigned count);
size_t finishGm206DrawBatch(struct Gm206DrawBatch* batch);

size_t finishQueuedGm206DrawBatch(struct Gm206DrawBatch* batch);
