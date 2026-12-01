/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "gm206_2d.h"
#include "gm206_fifo.h"
#include "gm206_grctx.h"

bool openGm206GrQueue(struct Gm206Queue* queue, struct Gm206Fifo* fifo, const struct Gm206GrContext* ctx);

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
