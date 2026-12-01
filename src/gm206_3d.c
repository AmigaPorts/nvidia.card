/* SPDX-License-Identifier: MIT
 * Copyright (c) 2020 NVIDIA Corporation. See COPYING.NVIDIA.
 * Command fields from NVIDIA open-gpu-doc classes/3d/clb197.h.
 * TOP routing follows Nouveau nvkm/subdev/top/gk104.c. Copyright 2014 Red Hat Inc.
 * See COPYING.MIT.
 */
#include "gm206_3d.h"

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

static bool validTarget(const struct Gm206Surface* s, struct Gm206Rect rect, uint64_t fence, uint32_t sequence)
{
    const uint64_t limit = UINT64_C(1) << 40;
    if (!s || !sequence || !rect.width || !rect.height ||
        (s->format != GM206_A8R8G8B8 && s->format != GM206_R5G6B5) ||
        (s->address & 255) || s->address >= limit || (s->pitch & 31) || (s->pitch >> 28) ||
        s->pitch < (unsigned)s->width * (s->format == GM206_R5G6B5 ? 2 : 4) ||
        s->bytes > limit - s->address || (uint64_t)s->pitch * s->height > s->bytes ||
        (unsigned)rect.x + rect.width > s->width || (unsigned)rect.y + rect.height > s->height ||
        (fence & 3) || fence > limit - 4 || (fence < s->address + s->bytes && fence + 4 > s->address)) {
        return false;
    }
    return true;
}

size_t encodeGm206GrClear(const struct Gm206Surface* s, struct Gm206Rect rect,
    const uint32_t color[4], uint64_t fence, uint32_t sequence, uint32_t* words, size_t capacity)
{
    if (!color || !words || !validTarget(s, rect, fence, sequence)) {
        return 0;
    }
    const uint32_t packet[] = {
        method(0, 1), 0xb197,
        method(0x0138, 1), 1, method(0x1558, 1), 1,
        method(0x121c, 1), 1, method(0x1538, 1), 0,
        method(0x0800, 9), (uint32_t)(s->address >> 32), (uint32_t)s->address, s->pitch,
        s->height, s->format, 0x1000, 1, 0, 0,
        method(0x0ff4, 2), (uint32_t)s->width << 16, (uint32_t)s->height << 16,
        method(0x0d6c, 2), ((uint32_t)(rect.x + rect.width) << 16) | rect.x,
        ((uint32_t)(rect.y + rect.height) << 16) | rect.y,
        method(0x10f8, 1), 0x10,
        method(0x0d80, 4), color[0], color[1], color[2], color[3],
        method(0x19d0, 1), 0x3c,
        method(0x0110, 1), 0,
        method(0x1b00, 4), (uint32_t)(fence >> 32), (uint32_t)fence, sequence, 0x1000f010
    };
    size_t count = sizeof(packet) / sizeof(*packet);
    if (count > capacity) {
        return 0;
    }
    for (size_t i = 0; i < count; ++i) {
        words[i] = packet[i];
    }
    return count;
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
    0x0000000f, 0x00000000, 0xe4200701, 0x005c0401, 0xcff7ff04, 0xe003ff87,
    0x00470404, 0x50800000, 0x0047ff00, 0xe043ff88, 0xe8200721, 0x001d8400,
    0x4047ff01, 0xe043ff88, 0x8047ff02, 0xe043ff88, 0xc047ff03, 0xe043ff88,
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

size_t encodeGm206Triangles(const struct Gm206Surface* s, struct Gm206Rect rect, const uint32_t viewport[6],
    uint64_t programs, uint64_t vertex_data, unsigned vertices, uint64_t fence, uint32_t sequence,
    uint32_t* words, size_t capacity)
{
    const uint64_t limit = UINT64_C(1) << 40;
    uint64_t bytes = (uint64_t)vertices * 20;
    if (!words || !viewport || !vertices || vertices % 3 || !validTarget(s, rect, fence, sequence) ||
        (programs & 255) || programs > limit - 512 || (vertex_data & 3) || vertex_data >= limit ||
        bytes > limit - vertex_data) {
        return 0;
    }
    uint64_t end = vertex_data + bytes - 1;
    const uint32_t packet[] = {
        method(0, 1), 0xb197,
        method(0x0138, 1), 1, method(0x1558, 1), 1,
        method(0x121c, 1), 1, method(0x1538, 1), 0,
        method(0x0800, 9), (uint32_t)(s->address >> 32), (uint32_t)s->address, s->pitch,
        s->height, s->format, 0x1000, 1, 0, 0,
        method(0x0ff4, 2), (uint32_t)s->width << 16, (uint32_t)s->height << 16,
        method(0x0c00, 4), (uint32_t)s->width << 16, (uint32_t)s->height << 16, 0, 0x3f800000,
        method(0x0e00, 3), 1, ((uint32_t)(rect.x + rect.width) << 16) | rect.x,
        ((uint32_t)(rect.y + rect.height) << 16) | rect.y,
        method(0x0a00, 7), viewport[0], viewport[1], viewport[2], viewport[3], viewport[4], viewport[5], 0x6420,
        method(0x192c, 1), 1, method(0x193c, 1), 0, method(0x13ac, 1), 0,
        method(0x037c, 1), 1, method(0x0dac, 2), 0x1b02, 0x1b02,
        method(0x12cc, 1), 0, method(0x12ec, 1), 0, method(0x1360, 1), 0,
        method(0x1918, 1), 0, method(0x1a00, 1), 0x1111, method(0x0fac, 1), 1,
        method(0x11e0, 4), 0x88888888, 0x88888888, 0x88888888, 0x88888888,
        method(0x1608, 2), (uint32_t)(programs >> 32), (uint32_t)programs,
        method(0x021c, 1), 0x1011,
        method(0x2040, 4), 0x11, VERTEX_START, 0, 8,
        method(0x2140, 4), 0x51, FRAGMENT_START, 0, 8,
        // Interleaved XYZW float followed by normalized RGBA8.
        method(0x1160, 2), 0x38200000, 0x11400800,
        method(0x1c00, 3), 0x1014, (uint32_t)(vertex_data >> 32), (uint32_t)vertex_data,
        method(0x1f00, 2), (uint32_t)(end >> 32), (uint32_t)end,
        method(0x1618, 1), 4, method(0x0d74, 2), 0, vertices, method(0x1614, 1), 0,
        method(0x0110, 1), 0,
        method(0x1b00, 4), (uint32_t)(fence >> 32), (uint32_t)fence, sequence, 0x1000f010
    };
    size_t count = sizeof(packet) / sizeof(*packet);
    if (count > capacity) {
        return 0;
    }
    for (size_t i = 0; i < count; ++i) {
        words[i] = packet[i];
    }
    return count;
}
