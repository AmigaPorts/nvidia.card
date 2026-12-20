/* SPDX-License-Identifier: MIT
 * Copyright (c) 2020 NVIDIA Corporation. See COPYING.NVIDIA.
 * Command fields from NVIDIA open-gpu-doc classes/3d/clb197.h and
 * open-gpu-kernel-modules src/common/sdk/nvidia/inc/class/clb0b5.h
 * (Copyright (c) 2019, NVIDIA CORPORATION, MIT).
 * Resolve fields from NVIDIA open-gpu-doc classes/twod/cl902d.h.
 * TOP routing follows Nouveau nvkm/subdev/top/gk104.c. Copyright 2014 Red Hat Inc.
 * See COPYING.MIT.
 */
#include "gm206_3d.h"
#include "gm206_dma.h"

bool openGm206GrQueue(struct Gm206Queue* queue, struct Gm206Fifo* fifo, const struct Gm206GrContext* ctx)
{
    if (!queue || queue->fifo || !fifo || !fifo->owned || !ctx || !ctx->ready || ctx->bound) {
        return false;
    }
    const struct NvidiaRegisters* r = &fifo->io.registers;
    if (r->size < 0x22800 || ((r->read32(r->context, 0) >> 20) & 511) != 0x126) {
        return false;
    }

    uint32_t gr_run = 16, gr_reset = 32, unsupported = 0;
    uint32_t copy_engines[16] = {0};
    unsigned run_engines[16] = {0};
    uint32_t engine = 32, run = 32, reset = 32, type = UINT32_MAX;
    for (unsigned i = 0; i < 64; ++i) {
        uint32_t data = r->read32(r->context, 0x22700 + i * 4);
        if (data == UINT32_MAX) {
            return false;
        }
        if (!(data & 3)) {
            continue;
        }
        if ((data & 3) == 2) {
            if (data & 0x20) {
                engine = data >> 26 & 15;
            }
            if (data & 0x10) {
                run = data >> 21 & 15;
            }
            if (data & 4) {
                reset = data >> 9 & 31;
            }
        } else if ((data & 3) == 3) {
            type = (data & 0x7ffffffcu) >> 2;
        }
        if (data >> 31) {
            continue;
        }
        if (run < 16 && engine < 16) {
            run_engines[run] |= 1u << engine;
            if (!type && reset < 32 && gr_run == 16) {
                gr_run = run;
                gr_reset = reset;
            } else if (type >= 1 && type <= 3 && reset < 32) {
                copy_engines[run] |= 1u << reset;
            } else {
                unsupported |= 1u << run;
            }
        }
        type = UINT32_MAX;
        engine = run = reset = 32;
    }
    if (gr_run >= 16 || ((unsupported | fifo->runlists) & (1u << gr_run))) {
        return false;
    }

    uint32_t count = r->read32(r->context, 0x2004) & 255;
    for (unsigned p = 0; p < count && count <= 32; ++p) {
        uint32_t routes = r->read32(r->context, 0x2390 + p * 4);
        if (routes == UINT32_MAX || !(routes & (1u << gr_run)) || (fifo->pbdmas & (1u << p))) {
            continue;
        }
        // The PBDMA stops with ENG_RESET if any engine on this runlist
        // is held in reset. GM206 pairs GR with an integrated copy engine.
        uint32_t enabled = r->read32(r->context, 0x200);
        if (enabled == UINT32_MAX || !(enabled & (1u << gr_reset)) ||
            r->read32(r->context, 0x40108 + p * 0x2000)) {
            return false;
        }
        uint32_t needed = copy_engines[gr_run] & ~enabled;
        if (needed) {
            fifo->io.write32(r->context, 0x200, enabled | needed);
        }
        bool opened = r->read32(r->context, 0x200) == (enabled | needed) &&
            openGm206Queue(queue, fifo, &ctx->vm, ctx->queue, ctx->entries_va, gr_run, p, gr_reset, ctx->image_va);
        if (queue->fifo) {
            queue->pmc_restore |= needed;
            queue->gr_engines = run_engines[gr_run];
        } else if (needed) {
            fifo->io.write32(r->context, 0x200, enabled);
        }
        return opened;
    }
    return false;
}

static uint32_t method(unsigned address, unsigned count)
{
    return 0x20000000u | (count << 16) | (address >> 2);
}

static unsigned surfaceBytes(enum Gm206PixelFormat format)
{
    return format == GM206_R5G6B5 || format == GM206_Z16_UNORM ? 2 : 4;
}

static bool validTarget(const struct Gm206Surface* s, struct Gm206Rect rect, uint64_t fence, uint32_t sequence)
{
    const uint64_t limit = UINT64_C(1) << 40;
    if (!s || !sequence || !rect.width || !rect.height ||
        (s->format != GM206_A8R8G8B8 && s->format != GM206_A8B8G8R8 &&
            s->format != GM206_R5G6B5 && s->format != GM206_Z16_UNORM) ||
        s->address >= limit || (s->pitch >> 28) ||
        s->pitch < (unsigned)s->width * surfaceBytes(s->format) ||
        s->bytes > limit - s->address || (uint64_t)s->pitch * s->height > s->bytes ||
        (unsigned)rect.x + rect.width > s->width || (unsigned)rect.y + rect.height > s->height ||
        (fence & 3) || fence > limit - 4 || (fence < s->address + s->bytes && fence + 4 > s->address)) {
        return false;
    }
    return true;
}

static bool validFactor(unsigned factor)
{
    return factor <= 1 || (factor >= 0x300 && factor <= 0x308) || (factor >= 0x8001 && factor <= 0x8004);
}

static bool validEquation(unsigned op)
{
    return op >= 0x8006 && op <= 0x800b && op != 0x8009;
}

static bool validStencilOp(unsigned op)
{
    // ZERO, INVERT, KEEP through DECR, and the two wrapping operations.
    return op == 0 || op == 0x150a || (op >= 0x1e00 && op <= 0x1e03) ||
        op == 0x8507 || op == 0x8508;
}

static bool validStencilFace(const struct Gm206StencilFace* face)
{
    return face->func >= 0x200 && face->func <= 0x207 && validStencilOp(face->fail) &&
        validStencilOp(face->zfail) && validStencilOp(face->zpass);
}

static bool validState(const struct Gm206Surface* s, const struct Gm206GrState* state)
{
    if (!state) {
        return s->format != GM206_Z16_UNORM && !((s->address | s->pitch) & 127);
    }
    const uint64_t limit = UINT64_C(1) << 40;
    unsigned scale = state->msaa4 ? 2 : 1;
    uint32_t rows = (s->height * scale + 7u) & ~7u;
    if (state->msaa4 && (s->format == GM206_Z16_UNORM || s->pitch < 2u * s->width * surfaceBytes(s->format))) {
        return false;
    }
    if ((s->address & 4095) || (s->pitch & 63) || (uint64_t)s->pitch * rows > s->bytes || state->channels > 15) {
        return false;
    }
    if ((state->alpha_func && (state->alpha_func < 0x200 || state->alpha_func > 0x207)) ||
        (state->depth_func && (state->depth_func < 0x200 || state->depth_func > 0x207)) ||
        (state->blend && (!validEquation(state->equation_rgb) || !validEquation(state->equation_alpha) ||
            !validFactor(state->src_rgb) || !validFactor(state->dst_rgb) ||
            !validFactor(state->src_alpha) || !validFactor(state->dst_alpha)))) {
        return false;
    }
    if ((state->stencil_test || state->clear_stencil) && (!state->depth || state->depth_bits != 24)) {
        return false;
    }
    if (state->stencil_test && ((state->front_face != 0x900 && state->front_face != 0x901) ||
        !validStencilFace(&state->stencil[0]) || !validStencilFace(&state->stencil[1]))) {
        return false;
    }
    if (s->format == GM206_Z16_UNORM) {
        return !state->channels && state->depth_bits == 16 && state->depth == s->address &&
            state->depth_pitch == s->pitch;
    }
    if (!state->depth) {
        return !state->clear_depth && !state->depth_func;
    }
    uint64_t bytes = (uint64_t)state->depth_pitch * rows;
    return (state->depth_bits == 16 || state->depth_bits == 24 || state->depth_bits == 32) &&
        !(state->depth & 4095) && !(state->depth_pitch & 63) &&
        state->depth_pitch >= s->width * scale * (state->depth_bits == 16 ? 2u : 4u) &&
        state->depth < limit && bytes <= limit - state->depth &&
        (s->address + s->bytes <= state->depth || state->depth + bytes <= s->address);
}

static size_t renderPacket(uint32_t* out, size_t capacity, const uint32_t* head, size_t count,
    const uint32_t* body, size_t body_count)
{
    if (count + body_count > capacity) {
        return 0;
    }
    for (size_t i = 0; i < count; ++i) {
        out[i] = head[i];
    }
    for (size_t i = 0; i < body_count; ++i) {
        out[count + i] = body[i];
    }
    return count + body_count;
}

static unsigned bindTarget(const struct Gm206Surface* s, const struct Gm206GrState* state, uint32_t* words)
{
    bool depth = state && state->depth;
    bool color = s->format != GM206_Z16_UNORM;
    bool msaa = state && state->msaa4;
    unsigned height = msaa ? 2u * s->height : s->height;
    unsigned rows = (height + 7u) & ~7u;
    // The width register specifies the row stride in bytes for pitch layout
    // and in elements for block layout. The clip still uses the visible width.
    unsigned width = s->pitch;
    if (state) {
        width /= surfaceBytes(s->format);
    }

    const uint32_t packet[] = {
        method(0, 1), 0xb197,
        method(0x0138, 1), 1, method(0x1558, 1), 1,
        // The layout is in samples, but the screen clip and viewport are in pixels.
        method(0x15d0, 1), msaa ? 2u : 0u, method(0x1534, 1), msaa,
        method(0x121c, 1), color, method(0x1538, 1), depth,
        method(0x0800, 9), (uint32_t)(s->address >> 32), (uint32_t)s->address, width,
        height, color ? s->format : 0, state ? 0u : 0x1000u, 1, state ? s->pitch * rows / 4 : 0, 0,
        method(0x19e0, 1), 0, // Color is allocated without compression tags.
        method(0x0ff4, 2), (uint32_t)s->width << 16, (uint32_t)s->height << 16,
    };
    unsigned length = sizeof(packet) / sizeof(*packet);
    for (unsigned i = 0; i < length; ++i) {
        words[i] = packet[i];
    }
    if (depth) {
        const uint32_t target[] = {
            method(0x0fe0, 5), (uint32_t)(state->depth >> 32), (uint32_t)state->depth,
            state->depth_bits == 16 ? 0x13u : state->depth_bits == 24 ? 0x14u : 0x0au,
            0, state->depth_pitch * rows / 4,
            method(0x1228, 3), state->depth_pitch / (state->depth_bits == 16 ? 2u : 4u), height, 1,
            method(0x19cc, 1), 0
        };
        for (unsigned i = 0; i < sizeof(target) / sizeof(*target); ++i) {
            words[length++] = target[i];
        }
        if (state->depth_bits == 24) {
            words[length++] = method(0x111c, 1);
            words[length++] = 0; // Packed stencil uses the uncompressed depth allocation.
        }
    }
    return length;
}

static size_t encodeClear(const struct Gm206Surface* s, struct Gm206Rect rect, const struct Gm206GrState* state,
    const uint32_t color[4], uint64_t fence, uint32_t sequence, uint32_t* words, size_t capacity)
{
    if (!color || !words || !validTarget(s, rect, fence, sequence) || !validState(s, state)) {
        return 0;
    }
    uint32_t setup[64];
    unsigned setup_count = bindTarget(s, state, setup);
    bool stencil = state && state->clear_stencil;
    if (stencil) {
        // GLES clears with the front write mask, independent of the last draw.
        setup[setup_count++] = method(0x139c, 1);
        setup[setup_count++] = state->stencil[0].write_mask;
        setup[setup_count++] = method(0x0f58, 1);
        setup[setup_count++] = state->stencil[0].write_mask;
        setup[setup_count++] = method(0x0da0, 1);
        setup[setup_count++] = state->stencil_value;
    }
    const uint32_t packet[] = {
        method(0x0d6c, 2), ((uint32_t)(rect.x + rect.width) << 16) | rect.x,
        ((uint32_t)(rect.y + rect.height) << 16) | rect.y,
        method(0x10f8, 1), 0x10u | stencil,
        method(0x0d80, 4), color[0], color[1], color[2], color[3],
        method(0x0d90, 1), state ? state->depth_value : 0,
        method(0x19d0, 1), state ? (state->channels << 2) | (stencil << 1) | state->clear_depth : 0x3c
    };
    return renderPacket(words, capacity, setup, setup_count, packet, sizeof(packet) / sizeof(*packet));
}

size_t encodeGm206GrClear(const struct Gm206Surface* s, struct Gm206Rect rect,
    const uint32_t color[4], uint64_t fence, uint32_t sequence, uint32_t* words, size_t capacity)
{
    return encodeGm206TiledClear(s, rect, NULL, color, fence, sequence, words, capacity);
}


// Maxwell program headers and scheduled instructions. The VP copies clip
// position and RGBA to the fragment interpolator. The FP perspective-
// interpolates RGBA and writes its four components to color target zero.
static const uint32_t clipVertex[] = {
    0x02000461, 0x00000000, 0x00000000, 0x00000000, 0x000ff000, 0x00000000,
    0x000000ff, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x000ff000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0xe4200701, 0x002b8400, 0x0807ff00, 0xefd9ff80,
    0x0907ff04, 0xefd9ff80, 0x0707ff00, 0xeff1ff80, 0xfc0013e1, 0x001f800c,
    0x0807ff04, 0xeff1ff80, 0x0007000f, 0xe3000000, 0x00070f00, 0x50b00000,
};

static const uint32_t colorFragment[] = {
    0x00001462, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x80000000,
    0x000000aa, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x0000000f, 0x00000000, 0xe5e0070f, 0x005c0401, 0xcff7ff04, 0xe003ff87,
    0x00470405, 0x50800000, 0x0057ff00, 0xe043ff88, 0xe8200721, 0x001d8400,
    0x4057ff01, 0xe043ff88, 0x8057ff02, 0xe043ff88, 0xc057ff03, 0xe043ff88,
    0xfc007fe0, 0x001f8000, 0x0007000f, 0xe3000000, 0x00070f00, 0x50b00000,
    0x00070f00, 0x50b00000,
};

// Each 80-byte shader header ends at a 128-byte instruction boundary.
enum { VERTEX_START = 0x30, FRAGMENT_START = 0x130 };

bool uploadGm206ClipPrograms(const struct Gm206Memory* mem, uint32_t offset)
{
    if (!mem || !mem->write32 || (offset & 255) || offset > mem->bar1.size ||
        mem->bar1.size - offset < FRAGMENT_START + sizeof(colorFragment)) {
        return false;
    }
    for (unsigned i = 0; i < sizeof(clipVertex) / 4; ++i) {
        mem->write32(mem->bar1.context, offset + VERTEX_START + i * 4, clipVertex[i]);
    }
    for (unsigned i = 0; i < sizeof(colorFragment) / 4; ++i) {
        mem->write32(mem->bar1.context, offset + FRAGMENT_START + i * 4, colorFragment[i]);
    }
    return true;
}

static unsigned bindStencil(const struct Gm206GrState* state, uint32_t* words)
{
    if (!state || !state->stencil_test) {
        words[0] = method(0x1380, 1);
        words[1] = 0;
        return 2;
    }

    const struct Gm206StencilFace* front = &state->stencil[0];
    const struct Gm206StencilFace* back = &state->stencil[1];
    const uint32_t packet[] = {
        method(0x191c, 1), state->front_face,
        method(0x1380, 8), 1, front->fail, front->zfail, front->zpass,
        front->func, front->ref, front->read_mask, front->write_mask,
        method(0x1594, 5), 1, back->fail, back->zfail, back->zpass, back->func,
        method(0x0f54, 3), back->ref, back->write_mask, back->read_mask,
    };
    for (unsigned i = 0; i < sizeof(packet) / sizeof(*packet); ++i) {
        words[i] = packet[i];
    }
    return sizeof(packet) / sizeof(*packet);
}

static unsigned bindIndexBuffer(const struct Gm206IndexBuffer* indices, unsigned vertices, uint32_t* words)
{
    const uint64_t limit = UINT64_C(1) << 40;
    unsigned width = indices->element_bytes;
    if ((width != 1 && width != 2 && width != 4) || (indices->address & (width - 1)) ||
        !indices->count || indices->count - 1 > UINT32_MAX - indices->first ||
        indices->address >= limit || indices->bytes > limit - indices->address ||
        ((uint64_t)indices->first + indices->count) * width > indices->bytes ||
        indices->min_index > indices->max_index ||
        (width == 1 && indices->max_index > UINT8_MAX) || (width == 2 && indices->max_index > UINT16_MAX) ||
        (int64_t)indices->min_index + indices->fetch_base < 0 ||
        (int64_t)indices->max_index + indices->fetch_base >= vertices) {
        return 0;
    }

    uint64_t end = indices->address + indices->bytes - 1;
    words[0] = method(0x1644, 1);
    words[1] = 0;
    words[2] = method(0x17c8, 5);
    words[3] = (uint32_t)(indices->address >> 32);
    words[4] = (uint32_t)indices->address;
    words[5] = (uint32_t)(end >> 32);
    words[6] = (uint32_t)end;
    words[7] = width >> 1;
    return 8;
}

static unsigned setIndexBases(const struct Gm206IndexBuffer* indices, bool restore, uint32_t* words)
{
    unsigned n = 0;
    if (indices->fetch_base) {
        words[n++] = method(0x1434, 1);
        words[n++] = restore ? 0 : (uint32_t)indices->fetch_base;
    }
    if (indices->vertex_id_base) {
        words[n++] = method(0x1118, 1);
        words[n++] = restore ? 0 : (uint32_t)indices->vertex_id_base;
    }
    return n;
}

static size_t encodeTiledDraw(const struct Gm206Surface* s, struct Gm206Rect rect, const struct Gm206GrState* state, const uint32_t viewport[6],
    uint64_t programs, uint64_t vertex_data, unsigned vertices, uint64_t fence, uint32_t sequence,
    uint32_t* words, size_t capacity, bool bind_target)
{
    const uint64_t limit = UINT64_C(1) << 40;
    const struct Gm206TextureBindings* textures = state ? state->textures : NULL;
    bool programmable = state && state->program_binding;
    unsigned stride = programmable ? state->program_stride : textures ? 36 : 20;
    uint64_t bytes = (uint64_t)vertices * stride;
    if (!words || !viewport || !vertices || (!programmable && vertices % 3) ||
        (programmable && (state->primitive > 6 || stride > 256 || stride % 4)) || !validTarget(s, rect, fence, sequence) || !validState(s, state) ||
        (programs & 255) || programs > limit - 512 || (vertex_data & 3) || vertex_data >= limit ||
        bytes > limit - vertex_data) {
        return 0;
    }
    if (state && state->raster_face &&
        ((state->front_face != 0x900 && state->front_face != 0x901) ||
         (state->cull_face && state->cull_face != 0x404 && state->cull_face != 0x405 && state->cull_face != 0x408))) {
        return 0;
    }
    uint64_t end = vertex_data + bytes - 1;
    uint32_t setup[67];
    unsigned setup_count = bind_target ? bindTarget(s, state, setup) : 0;
    setup_count += bindStencil(state, setup + setup_count);
    if (state && state->raster_face) {
        setup[setup_count++] = method(0x191c, state->cull_face ? 2 : 1);
        setup[setup_count++] = state->front_face;
        if (state->cull_face) {
            setup[setup_count++] = state->cull_face;
        }
    }
    unsigned mask = state ? state->channels : 15;
    uint32_t blend[4] = {0};
    if (state && state->blend) {
        for (unsigned i = 0; i < 4; ++i) {
            blend[i] = state->blend_color[i];
        }
    }
    // Rotated four-sample pattern in sixteenths of a pixel (Y:X nibbles).
    const uint32_t positions = state && state->msaa4 ? 0xeaa26e26u : 0x88888888u;
    const uint32_t raster[] = {
        method(0x0c00, 4), (uint32_t)s->width << 16, (uint32_t)s->height << 16, 0, 0x3f800000,
        method(0x0e00, 3), 1, ((uint32_t)(rect.x + rect.width) << 16) | rect.x,
        ((uint32_t)(rect.y + rect.height) << 16) | rect.y,
        method(0x0a00, 7), viewport[0], viewport[1], viewport[2], viewport[3], viewport[4], viewport[5], 0x6420,
        method(0x192c, 1), 1, method(0x193c, 1), 0, method(0x13ac, 1), 0,
        method(0x037c, 1), 1, method(0x0dac, 2), 0x1b02, 0x1b02,
        method(0x12cc, 1), state && state->depth_func,
        method(0x12e8, 2), state && state->depth_write, state && state->alpha_func,
        method(0x130c, 3), state && state->depth_func ? state->depth_func : 0x207u,
        state ? state->alpha_ref : 0, state && state->alpha_func ? state->alpha_func : 0x207u,
        method(0x0dc8, 1), state && state->polygon_offset,
        method(0x156c, 1), state ? state->offset_factor : 0, method(0x15bc, 1), state ? state->offset_units : 0,
        method(0x131c, 4), blend[0], blend[1], blend[2], blend[3],
        method(0x133c, 6), 1, state && state->blend ? state->equation_rgb : 0x8006u,
        0x4000 | (state && state->blend ? state->src_rgb : 1), 0x4000 | (state && state->blend ? state->dst_rgb : 0),
        state && state->blend ? state->equation_alpha : 0x8006u, 0x4000 | (state && state->blend ? state->src_alpha : 1),
        method(0x1358, 3), 0x4000 | (state && state->blend ? state->dst_alpha : 0), 1, state && state->blend,
        method(0x1918, 1), state && state->raster_face && state->cull_face, method(0x1a00, 1), (mask & 1) | ((mask & 2) << 3) | ((mask & 4) << 6) | ((mask & 8) << 9), method(0x0fac, 1), 1,
        method(0x11e0, 4), positions, positions, positions, positions,
    };
    const uint32_t clip_input[] = {
        method(0x1608, 2), (uint32_t)(programs >> 32), (uint32_t)programs,
        method(0x021c, 1), 0x1011,
        method(0x2040, 4), 0x11, VERTEX_START, 0, 8,
        method(0x2140, 4), 0x51, FRAGMENT_START, 0, 8,
        // Interleaved XYZW float followed by normalized RGBA8.
        method(0x1160, 3), 0x38200000, 0x11400800, 0x38200040,
        method(0x1c00, 3), 0x1014, (uint32_t)(vertex_data >> 32), (uint32_t)vertex_data,
        method(0x1f00, 2), (uint32_t)(end >> 32), (uint32_t)end,
    };
    const struct Gm206IndexBuffer* indices = state ? state->indices : NULL;
    uint32_t index_binding[12], restore[4];
    unsigned index_words = 0, restore_words = 0;
    if (indices) {
        if (!programmable) {
            return 0;
        }
        index_words = bindIndexBuffer(indices, vertices, index_binding);
        if (!index_words) {
            return 0;
        }
        index_words += setIndexBases(indices, false, index_binding + index_words);
        restore_words = setIndexBases(indices, true, restore);
    } else if (programmable && state->array_id_base) {
        index_binding[index_words++] = method(0x1118, 1);
        index_binding[index_words++] = (uint32_t)state->array_id_base;
        restore[restore_words++] = method(0x1118, 1);
        restore[restore_words++] = 0;
    }

    const uint32_t draw[] = {
        method(0x1618, 1), programmable ? state->primitive : 4,
        method(indices ? 0x17dc : 0x0d74, 2), indices ? indices->first : 0, indices ? indices->count : vertices,
        method(0x1614, 1), 0,
    };
    uint32_t texture_input[64];
    const uint32_t* input = clip_input;
    size_t input_words = sizeof(clip_input) / sizeof(*clip_input);
    if (textures) {
        input_words = encodeGm206TexturedInput(textures, programs, vertex_data, vertices, texture_input, 64);
        if (!input_words) {
            return 0;
        }
        input = texture_input;
    }
    if (programmable) {
        input = state->program_binding;
        input_words = state->program_words;
    }

    size_t raster_words = sizeof(raster) / sizeof(*raster);
    size_t draw_words = sizeof(draw) / sizeof(*draw);
    size_t fixed_words = setup_count + raster_words + index_words + draw_words + restore_words;
    if (fixed_words > capacity || input_words > capacity - fixed_words) {
        return 0;
    }
    size_t n = renderPacket(words, capacity, setup, setup_count, raster, raster_words);
    n += renderPacket(words + n, capacity - n, input, input_words, index_binding, index_words);
    return n + renderPacket(words + n, capacity - n, draw, draw_words, restore, restore_words);
}

enum { GM206_DRAW_RELEASE_WORDS = 7 };

static void encodeEndReport(uint32_t* words, uint64_t fence, uint32_t sequence)
{
    words[0] = method(0x1b00, 4);
    words[1] = (uint32_t)(fence >> 32);
    words[2] = (uint32_t)fence;
    words[3] = sequence;
    words[4] = 0x1000f010;
}

static void encodeDrawRelease(uint32_t* words, uint64_t fence, uint32_t sequence)
{
    words[0] = method(0x0110, 1);
    words[1] = 0;
    encodeEndReport(words + 2, fence, sequence);
}

size_t encodeGm206TiledClear(const struct Gm206Surface* s, struct Gm206Rect rect, const struct Gm206GrState* state,
    const uint32_t color[4], uint64_t fence, uint32_t sequence, uint32_t* words, size_t capacity)
{
    if (capacity < GM206_DRAW_RELEASE_WORDS) {
        return 0;
    }
    size_t n = encodeClear(s, rect, state, color, fence, sequence, words, capacity - GM206_DRAW_RELEASE_WORDS);
    if (!n) {
        return 0;
    }
    encodeDrawRelease(words + n, fence, sequence);
    return n + GM206_DRAW_RELEASE_WORDS;
}

bool appendGm206Clear(struct Gm206DrawBatch* batch, const struct Gm206Surface* surface,
    struct Gm206Rect rect, const struct Gm206GrState* state, const uint32_t color[4])
{
    if (!batch || !batch->words || batch->sealed || batch->used > batch->capacity ||
        batch->capacity > GM206_GR_DMA_PUSH_WORDS) {
        return false;
    }
    size_t n = encodeClear(surface, rect, state, color, batch->fence, batch->sequence,
        batch->words + batch->used, batch->capacity - batch->used);
    if (n && batch->target) {
        batch->target->valid = false;
    }
    batch->used += n;
    return n != 0;
}

size_t encodeGm206TiledTriangles(const struct Gm206Surface* s, struct Gm206Rect rect, const struct Gm206GrState* state, const uint32_t viewport[6],
    uint64_t programs, uint64_t vertex_data, unsigned vertices, uint64_t fence, uint32_t sequence,
    uint32_t* words, size_t capacity)
{
    if (capacity < GM206_DRAW_RELEASE_WORDS) {
        return 0;
    }
    size_t n = encodeTiledDraw(s, rect, state, viewport, programs, vertex_data, vertices, fence, sequence,
        words, capacity - GM206_DRAW_RELEASE_WORDS, true);
    if (!n) {
        return 0;
    }
    encodeDrawRelease(words + n, fence, sequence);
    return n + GM206_DRAW_RELEASE_WORDS;
}

// Legacy shaders can read FRONT_FACE even with culling and stencil disabled.
// Restore the channel's preceding legacy state when returning to such a draw.
static void restorePolygonFacing(uint32_t* words, uint16_t front)
{
    words[0] = method(0x1918, 2);
    words[1] = 0;
    words[2] = front;
}

static bool sameDrawTarget(const struct Gm206DrawTarget* target, const struct Gm206Surface* surface,
    const struct Gm206GrState* state)
{
    return target && target->valid && surface && state && target->surface.address == surface->address &&
        target->surface.pitch == surface->pitch && target->surface.format == surface->format &&
        target->surface.width == surface->width && target->surface.height == surface->height &&
        target->depth == state->depth && target->depth_bits == state->depth_bits &&
        target->depth_pitch == state->depth_pitch && target->msaa4 == state->msaa4;
}

bool appendGm206Draw(struct Gm206DrawBatch* batch, const struct Gm206Surface* surface,
    struct Gm206Rect rect, const struct Gm206GrState* state, const uint32_t viewport[6],
    uint64_t programs, uint64_t vertices, unsigned count)
{
    if (!batch || !batch->words || batch->sealed || batch->capacity > GM206_GR_DMA_PUSH_WORDS ||
        batch->used > batch->capacity || batch->capacity - batch->used < GM206_DRAW_RELEASE_WORDS) {
        return false;
    }

    bool explicit_face = state && state->raster_face;
    size_t restore = batch->raster_active && !explicit_face ? 3 : 0;
    size_t space = batch->capacity - batch->used - GM206_DRAW_RELEASE_WORDS;
    if (space < restore || (explicit_face && batch->legacy_front_face != 0x900 && batch->legacy_front_face != 0x901)) {
        return false;
    }

    uint32_t* words = batch->words + batch->used;
    bool bind_target = !sameDrawTarget(batch->target, surface, state);
    size_t n = encodeTiledDraw(surface, rect, state, viewport, programs, vertices, count, batch->fence,
        batch->sequence, words + restore, space - restore, bind_target);
    if (!n) {
        return false;
    }
    if (bind_target && batch->target) {
        batch->target->valid = state != NULL;
        if (state) {
            *batch->target = (struct Gm206DrawTarget){
                .surface = *surface, .depth = state->depth, .depth_pitch = state->depth_pitch,
                .depth_bits = state->depth_bits, .msaa4 = state->msaa4, .valid = true,
            };
        }
    }
    if (restore) {
        restorePolygonFacing(words, batch->legacy_front_face);
    }
    if (!explicit_face && state && state->stencil_test) {
        batch->legacy_front_face = state->front_face;
    }
    batch->raster_active = explicit_face;
    batch->used += restore + n;
    return true;
}

static size_t finishBatch(struct Gm206DrawBatch* batch, bool asynchronous)
{
    unsigned n = asynchronous ? 5 : GM206_DRAW_RELEASE_WORDS;
    if (!batch || !batch->used || !batch->words || batch->sealed || batch->capacity > GM206_GR_DMA_PUSH_WORDS ||
        batch->used > batch->capacity || batch->capacity - batch->used < n) {
        return 0;
    }

    if (batch->raster_active) {
        if (batch->capacity - batch->used - n < 3) {
            return 0;
        }
        restorePolygonFacing(batch->words + batch->used, batch->legacy_front_face);
        batch->used += 3;
        batch->raster_active = false;
    }

    if (asynchronous) {
        // B197 RELEASE after all pipeline operations, with memory flush enabled.
        encodeEndReport(batch->words + batch->used, batch->fence, batch->sequence);
    } else {
        encodeDrawRelease(batch->words + batch->used, batch->fence, batch->sequence);
    }
    batch->used += n;
    batch->sealed = true;
    return batch->used;
}


size_t encodeGm206Triangles(const struct Gm206Surface* s, struct Gm206Rect rect, const uint32_t viewport[6],
    uint64_t programs, uint64_t vertex_data, unsigned vertices, uint64_t fence, uint32_t sequence,
    uint32_t* words, size_t capacity)
{
    return encodeGm206TiledTriangles(s, rect, NULL, viewport, programs, vertex_data, vertices, fence, sequence, words, capacity);
}


// B0B5 can resolve a pitch-linear P96 bitmap to or from a one-GOB
// Maxwell color target. Widths below are in bytes; remapping is disabled.
static size_t encodeColorTransfer(const struct Gm206Surface* linear, const struct Gm206Surface* tiled,
    struct Gm206Rect tiled_rect, unsigned linear_x, unsigned linear_y, bool store,
    uint64_t fence, uint32_t sequence, uint32_t* words, size_t capacity)
{
    if (!linear || !tiled || !words || linear->format != tiled->format ||
        linear_x > linear->width || linear_y > linear->height) {
        return 0;
    }

    struct Gm206Rect linear_rect = {linear_x, linear_y, tiled_rect.width, tiled_rect.height};
    if (!validTarget(linear, linear_rect, fence, sequence) || !validTarget(tiled, tiled_rect, fence, sequence) ||
        (tiled->address & 511) || tiled->pitch & 63 ||
        (linear->address < tiled->address + tiled->bytes && tiled->address < linear->address + linear->bytes)) {
        return 0;
    }

    unsigned cpp = surfaceBytes(linear->format);
    unsigned tiled_x = (unsigned)tiled_rect.x * cpp;
    unsigned rows = (tiled->height + 7u) & ~7u;
    if (tiled_x > UINT16_MAX || (uint64_t)rows * tiled->pitch > tiled->bytes) {
        return 0;
    }

    uint64_t linear_address = linear->address + (uint64_t)linear_y * linear->pitch + linear_x * cpp;
    uint64_t source = store ? tiled->address : linear_address;
    uint64_t dest = store ? linear_address : tiled->address;
    unsigned bytes = tiled_rect.width * cpp;
    unsigned source_pitch = store ? tiled->pitch : linear->pitch;
    unsigned dest_pitch = store ? linear->pitch : tiled->pitch;
    uint32_t tiled_origin = (uint32_t)tiled_rect.y << 16 | tiled_x;
    const uint32_t sub = 4u << 13;
    const uint32_t packet[] = {
        method(0, 1) | sub, 0xb0b5,
        method(0x240, 3) | sub, (uint32_t)(fence >> 32), (uint32_t)fence, sequence,
        method(store ? 0x728 : 0x70c, 6) | sub, 0x1000, tiled->pitch, rows, 1, 0, tiled_origin,
        method(0x400, 8) | sub, (uint32_t)(source >> 32), (uint32_t)source,
        (uint32_t)(dest >> 32), (uint32_t)dest, source_pitch, dest_pitch,
        bytes, tiled_rect.height, method(0x300, 1) | sub, 0x20e | (store ? 0x100 : 0x80)
    };
    return renderPacket(words, capacity, packet, sizeof(packet) / sizeof(*packet), NULL, 0);
}

size_t encodeGm206ColorTransfer(const struct Gm206Surface* linear, const struct Gm206Surface* tiled,
    bool store, uint64_t fence, uint32_t sequence, uint32_t* words, size_t capacity)
{
    if (!linear || !tiled || linear->width != tiled->width || linear->height != tiled->height) {
        return 0;
    }

    struct Gm206Rect all = {0, 0, tiled->width, tiled->height};
    return encodeColorTransfer(linear, tiled, all, 0, 0, store, fence, sequence, words, capacity);
}

static void acquireSequence(uint32_t *words, uint64_t fence, uint32_t sequence)
{
    // B06F SemaphoreA through SemaphoreD, using an equality wait.
    words[0] = 0x20040004u;
    words[1] = fence >> 32;
    words[2] = fence;
    words[3] = sequence;
    words[4] = 0x1001u;
}

bool encodeGm206InputUpload(uint64_t source, uint64_t dest, uint32_t bytes, uint64_t fence,
    uint32_t sequence, uint32_t* words, size_t capacity)
{
    const uint64_t limit = UINT64_C(1) << 40;
    if (!words || capacity < GM206_INPUT_UPLOAD_WORDS || !bytes || !sequence ||
        ((source | dest) & 3) || source >= limit || dest >= limit ||
        bytes > limit - source || bytes > limit - dest ||
        (source < dest + bytes && dest < source + bytes) || (fence & 15) || fence > limit - 16 ||
        (source < fence + 16 && fence < source + bytes) || (dest < fence + 16 && fence < dest + bytes)) {
        return false;
    }

    const uint32_t sub = 4u << 13;
    const uint32_t packet[] = {
        method(0, 1) | sub, 0xb0b5,
        method(0x0240, 3) | sub, (uint32_t)(fence >> 32), (uint32_t)fence, sequence,
        method(0x0400, 8) | sub, (uint32_t)(source >> 32), (uint32_t)source,
        (uint32_t)(dest >> 32), (uint32_t)dest, bytes, bytes, bytes, 1,
        // One linear copy, writeback, and a one-word completion report.
        method(0x0300, 1) | sub, 0x18e,
    };
    _Static_assert(sizeof(packet) / sizeof(*packet) == GM206_INPUT_COPY_WORDS,
        "Input upload must fill the reserved prefix");

    for (unsigned i = 0; i < sizeof(packet) / sizeof(*packet); ++i) {
        words[i] = packet[i];
    }
    acquireSequence(words + sizeof(packet) / sizeof(*packet), fence, sequence);
    return true;
}

static bool semaphoreIntersects(const struct Gm206Surface* surface, uint64_t address)
{
    return address < surface->address + surface->bytes && address + 16 > surface->address;
}

// Four samples occupy a 2x2 block in the uncompressed color plane.
// The 902D bilinear filter averages them at the center of each block.
// Keep the resolve on the graphics channel, including the completion report.
size_t encodeGm206Resolve4(const struct Gm206Surface* linear, const struct Gm206Surface* tiled,
    struct Gm206Rect rect, unsigned x, unsigned y, uint64_t fence, uint32_t sequence,
    uint32_t* words, size_t capacity)
{
    if (!linear || !tiled || !words || x > UINT16_MAX || y > UINT16_MAX ||
        linear->format != tiled->format || (tiled->format != GM206_A8R8G8B8 && tiled->format != GM206_R5G6B5) ||
        (linear->address & 255) || (linear->pitch & 127) || (fence & 15) ||
        fence > (UINT64_C(1) << 40) - 16 || semaphoreIntersects(linear, fence) || semaphoreIntersects(tiled, fence)) {
        return 0;
    }

    const struct Gm206Rect dest = {x, y, rect.width, rect.height};
    const struct Gm206GrState state = {.msaa4 = true};
    if (!validTarget(linear, dest, fence, sequence) || !validTarget(tiled, rect, fence, sequence) ||
        !validState(tiled, &state)) {
        return 0;
    }

    const uint32_t sub = GM206_2D_SUBCHANNEL << 13;
    const uint32_t packet[] = {
        method(0x0110, 1), 0, method(0x02d4, 1), 0, // Wait for rendering and flush the ROP cache.
        method(0, 1) | sub, GM206_2D_CLASS,
        method(0x0290, 1) | sub, 0, method(0x029c, 1) | sub, 0,
        method(0x02ac, 1) | sub, 3, method(0x02e0, 1) | sub, 0,
        method(0x0200, 2) | sub, linear->format, 1,
        method(0x0214, 5) | sub, linear->pitch, linear->width, linear->height,
        (uint32_t)(linear->address >> 32), (uint32_t)linear->address,
        method(0x0230, 4) | sub, tiled->format, 0, 0, 1,
        method(0x0244, 5) | sub, tiled->pitch, tiled->pitch / surfaceBytes(tiled->format), 2u * tiled->height,
        (uint32_t)(tiled->address >> 32), (uint32_t)tiled->address,
        method(0x0884, 3) | sub, 0x3f, 1, 0x11, // Corner origin, bilinear filtering.
        method(0x08b0, 12) | sub, x, y, rect.width, rect.height,
        0, 2, 0, 2, 0, 2u * rect.x + 1, 0, 2u * rect.y + 1,
        method(0x088c, 1) | sub, 0, // Restore point sampling for Picasso96.
    };
    const size_t count = sizeof(packet) / sizeof(*packet);
    if (capacity < count + GM206_DRAW_RELEASE_WORDS) {
        return 0;
    }

    renderPacket(words, capacity, packet, count, NULL, 0);
    encodeDrawRelease(words + count, fence, sequence);
    return count + GM206_DRAW_RELEASE_WORDS;
}

size_t encodeGm206QueuedStoreRect(const struct Gm206Surface* linear, const struct Gm206Surface* tiled,
    struct Gm206Rect rect, unsigned x, unsigned y, uint64_t drawn, uint64_t copied, uint64_t complete,
    uint32_t sequence, uint32_t* words, size_t capacity)
{
    const unsigned report_words = 5, acquire_words = 5;
    const unsigned head = report_words + acquire_words;
    const unsigned tail = acquire_words + report_words;
    const uint64_t max_fence = (UINT64_C(1) << 40) - 16;

    if (!linear || !tiled || !words || capacity < head + tail || (drawn | copied | complete) & 15 ||
        drawn > max_fence || copied > max_fence || complete > max_fence ||
        drawn == copied || drawn == complete || copied == complete || !sequence ||
        linear->address > max_fence || linear->bytes > max_fence + 16 - linear->address ||
        tiled->address > max_fence || tiled->bytes > max_fence + 16 - tiled->address) {
        return 0;
    }

    const uint64_t semaphores[] = {drawn, copied, complete};
    for (unsigned i = 0; i < sizeof(semaphores) / sizeof(*semaphores); ++i) {
        if (semaphoreIntersects(linear, semaphores[i]) || semaphoreIntersects(tiled, semaphores[i])) {
            return 0;
        }
    }

    size_t transfer = encodeColorTransfer(linear, tiled, rect, x, y, true, copied, sequence,
        words + head, capacity - head - tail);
    if (!transfer) {
        return 0;
    }

    // The GPU observes drawn before launching the companion copy engine.
    // Wait again after the transfer to protect the tiled source against the
    // next render and the linear destination against P96 or CPU access.
    encodeEndReport(words, drawn, sequence);
    acquireSequence(words + report_words, drawn, sequence);
    acquireSequence(words + head + transfer, copied, sequence);
    encodeEndReport(words + head + transfer + acquire_words, complete, sequence);
    return head + transfer + tail;
}

size_t encodeGm206QueuedStore(const struct Gm206Surface* linear, const struct Gm206Surface* tiled,
    uint64_t drawn, uint64_t copied, uint64_t complete, uint32_t sequence, uint32_t* words, size_t capacity)
{
    if (!linear || !tiled || linear->width != tiled->width || linear->height != tiled->height) {
        return 0;
    }

    struct Gm206Rect all = {0, 0, tiled->width, tiled->height};
    return encodeGm206QueuedStoreRect(linear, tiled, all, 0, 0, drawn, copied, complete, sequence, words, capacity);
}

size_t finishGm206DrawBatch(struct Gm206DrawBatch* batch)
{
    return finishBatch(batch, false);
}

size_t finishQueuedGm206DrawBatch(struct Gm206DrawBatch* batch)
{
    return finishBatch(batch, true);
}
