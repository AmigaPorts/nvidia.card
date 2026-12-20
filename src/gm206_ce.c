/* SPDX-License-Identifier: MIT
 * Copyright 2014, 2015, 2016 Red Hat Inc. See COPYING.MIT.
 * Copyright (c) 2019, 2021 NVIDIA Corporation. See COPYING.NVIDIA.
 * TOP enumeration follows Nouveau nvkm/subdev/top/gk104.c. Command methods
 * from NVIDIA open-gpu-doc classes/dma-copy/clb0b5.h; pitched rectangles
 * follow xf86-video-nouveau 1.0.18 nouveau_copya0b5.c. Constant remap
 * follows NVIDIA 515.43.04 uvm_maxwell_ce.c.
 */
#include "gm206_ce.h"

static bool findCe(const struct NvidiaRegisters* registers, uint32_t runlist_mask, uint32_t pbdma_mask,
    uint32_t reset_mask, struct Gm206CeRoute* route)
{
    if (!registers || !registers->read32 || !route || registers->size < 0x22800) {
        return false;
    }
    void* ctx = registers->context;
    uint32_t (*read32)(void*, uint32_t) = registers->read32;
    if (((read32(ctx, 0) >> 20) & 0x1ff) != 0x126) {
        return false;
    }

    struct Gm206CeRoute ce[2] = {0};
    unsigned candidates = 0;
    uint32_t other_runlists = runlist_mask;
    unsigned engine = 32, runlist = 32, reset = 32, type = UINT32_MAX, instance = 0;
    for (unsigned i = 0; i < 64; ++i) {
        uint32_t data = read32(ctx, 0x22700 + i * 4);
        if (data == UINT32_MAX) {
            return false;
        }
        switch (data & 3) {
            case 0:
                continue;
            case 1:
                instance = (data >> 26) & 15;
                break;
            case 2:
                if (data & 0x20) {
                    engine = (data >> 26) & 15;
                }
                if (data & 0x10) {
                    runlist = (data >> 21) & 15;
                }
                if (data & 4) {
                    reset = (data >> 9) & 31;
                }
                break;
            case 3:
                type = (data & 0x7ffffffcu) >> 2;
                break;
        }
        if (data >> 31) {
            continue;
        }
        if (runlist < 16 && reset < 32 && (runlist_mask & (1u << runlist))) {
            reset_mask |= 1u << reset;
        }
        if (type >= 1 && type <= 2 && !instance && runlist < 16 && engine < 16 && reset < 32) {
            unsigned index = type - 1;
            if (candidates & (1u << index)) {
                return false;
            }
            ce[index] = (struct Gm206CeRoute){index, engine, runlist, 0, reset};
            candidates |= 1u << index;
        } else if (runlist < 16) {
            other_runlists |= 1u << runlist;
        }
        type = UINT32_MAX;
        engine = runlist = reset = 32;
        instance = 0;
    }

    unsigned count = read32(ctx, 0x2004) & 255;
    if (!count || count > 32) {
        return false;
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (!(candidates & (1u << i)) || (other_runlists & (1u << ce[i].runlist)) ||
            (reset_mask & (1u << ce[i].reset_bit)) ||
            (runlist_mask && candidates == 3 &&
                (ce[0].runlist == ce[1].runlist || ce[0].reset_bit == ce[1].reset_bit))) {
            continue;
        }
        for (unsigned j = 0; j < count; ++j) {
            if (pbdma_mask & (1u << j)) {
                continue;
            }
            uint32_t mask = read32(ctx, 0x2390 + j * 4);
            if (mask != UINT32_MAX && (mask & (1u << ce[i].runlist))) {
                ce[i].pbdma = j;
                *route = ce[i];
                return true;
            }
        }
    }
    return false;
}

bool findGm206Ce(const struct NvidiaRegisters* registers, struct Gm206CeRoute* route)
{
    return findCe(registers, 0, 0, 0, route);
}

bool findUnusedGm206Ce(const struct Gm206Fifo* fifo, uint32_t reset_mask, struct Gm206CeRoute* route)
{
    uint32_t enabled = fifo->io.registers.read32(fifo->io.registers.context, 0x204);
    return enabled != UINT32_MAX &&
        findCe(&fifo->io.registers, fifo->runlists, fifo->pbdmas | ~enabled, reset_mask, route);
}

static uint32_t method(unsigned address, unsigned count)
{
    return 0x20000000u | (count << 16) | (GM206_CE_SUBCHANNEL << 13) | (address >> 2);
}

static uint32_t* copyLines(uint32_t* p, uint64_t src, uint64_t dst, unsigned src_pitch, unsigned dst_pitch,
    unsigned width_bytes, unsigned height, bool signal)
{
    *p++ = method(0x0400, 8);
    *p++ = src >> 32;
    *p++ = (uint32_t)src;
    *p++ = dst >> 32;
    *p++ = (uint32_t)dst;
    *p++ = src_pitch;
    *p++ = dst_pitch;
    *p++ = width_bytes;
    *p++ = height;
    *p++ = method(0x0300, 1);
    // Non-pipelined, L2 flush, pitch-linear on both sides, multiline.
    *p++ = 0x386 | (signal ? 8u : 0);
    return p;
}

struct Span {
    uint64_t start, end;
};

static bool overlaps(struct Span a, struct Span b)
{
    return a.start < b.end && b.start < a.end;
}

static unsigned pixelBytes(enum Gm206PixelFormat format)
{
    switch (format) {
        case GM206_I8:
            return 1;
        case GM206_R5G6B5:
            return 2;
        case GM206_A8R8G8B8:
            return 4;
        default:
            return 0;
    }
}

static bool pixels(const struct Gm206Surface* surface, unsigned x, unsigned y, unsigned w,
    unsigned h, unsigned cpp, struct Span* span)
{
    const uint64_t limit = UINT64_C(1) << 40;
    if (!surface || !w || !h || x >= surface->width || y >= surface->height || w > surface->width - x ||
        h > surface->height - y || surface->pitch < surface->width * cpp || surface->pitch > INT32_MAX ||
        surface->address >= limit || surface->bytes > limit - surface->address) {
        return false;
    }

    uint64_t first = (uint64_t)y * surface->pitch + x * cpp;
    uint64_t end = first + (uint64_t)(h - 1) * surface->pitch + w * cpp;
    if (end > surface->bytes) {
        return false;
    }
    *span = (struct Span){surface->address + first, surface->address + end};
    return true;
}

size_t encodeGm206CeCopy(const struct Gm206Surface* src, const struct Gm206Surface* dst,
    struct Gm206Rect rect, unsigned x, unsigned y, uint64_t scratch, uint32_t scratch_bytes,
    uint64_t fence, uint32_t sequence, uint32_t* words, size_t capacity)
{
    const uint64_t limit = UINT64_C(1) << 40;
    if (!words || !sequence || !src || !dst || src->format != dst->format ||
        (fence & 3) || fence > limit - 4) {
        return 0;
    }
    unsigned cpp = pixelBytes(src->format);
    struct Span from, to, completion = {fence, fence + 4};
    if (!cpp || !pixels(src, rect.x, rect.y, rect.width, rect.height, cpp, &from) ||
        !pixels(dst, x, y, rect.width, rect.height, cpp, &to) || overlaps(from, completion) ||
        overlaps(to, completion)) {
        return 0;
    }

    unsigned row = rect.width * cpp;
    unsigned rows_per_chunk = rect.height;
    bool stage = overlaps(from, to);
    if (stage && src->pitch == dst->pitch) {
        if (src->address == dst->address) {
            stage = x < rect.x + rect.width && rect.x < x + rect.width;
        } else {
            // With equal strides the same gap repeats on every row. Check
            // both directions in case the displaced view crosses a row end.
            uint64_t distance = to.start > from.start ? to.start - from.start : from.start - to.start;
            if (distance <= UINT32_MAX) {
                unsigned gap = (uint32_t)distance % src->pitch;
                stage = gap < row || src->pitch - gap < row;
            }
        }
    }
    unsigned launches = 1;
    if (stage) {
        // With identical strides, physical byte order also orders the rows.
        // For different strides, only a complete source snapshot is safe.
        if (scratch >= limit || scratch_bytes > limit - scratch || scratch_bytes < row) {
            return 0;
        }
        struct Span temp = {scratch, scratch + scratch_bytes};
        if (overlaps(temp, from) || overlaps(temp, to) || overlaps(temp, completion)) {
            return 0;
        }
        rows_per_chunk = scratch_bytes / row;
        if (src->pitch != dst->pitch && rows_per_chunk < rect.height) {
            return 0;
        }
        if (rows_per_chunk > rect.height) {
            rows_per_chunk = rect.height;
        }
        launches = 2 * ((rect.height + rows_per_chunk - 1) / rows_per_chunk);
    }
    size_t count = 6 + 11 * launches;
    if (count > capacity) {
        return 0;
    }

    uint32_t* p = words;
    *p++ = method(0, 1);
    *p++ = GM206_CE_CLASS;
    *p++ = method(0x0240, 3);
    *p++ = fence >> 32;
    *p++ = (uint32_t)fence;
    *p++ = sequence;

    if (!stage) {
        copyLines(p, from.start, to.start, src->pitch, dst->pitch, row, rect.height, true);
    } else {
        unsigned remaining = rect.height;
        while (remaining) {
            unsigned rows = remaining < rows_per_chunk ? remaining : rows_per_chunk;
            unsigned offset = to.start > from.start ? remaining - rows : rect.height - remaining;
            p = copyLines(p, from.start + (uint64_t)offset * src->pitch, scratch, src->pitch, row, row, rows, false);
            remaining -= rows;
            p = copyLines(p, scratch, to.start + (uint64_t)offset * dst->pitch, row, dst->pitch, row, rows,
                !remaining);
        }
    }
    return count;
}

enum {
    QUEUE_BYTES = (5 + GM206_CE_PACKET_SLOTS) * 4096,
    SCRATCH_BYTES = 1024 * 1024
};

uint32_t sizeGm206Ce(uint32_t aperture_size)
{
    if (!aperture_size) {
        return 0;
    }
    // Reserve enough for either supported page-table geometry. All GPU VAs
    // include the pitch, block-linear color and Z16 aliases of P96 memory.
    unsigned intervals = (aperture_size - 1) / (64u << 20) + 1;
    unsigned tables16 = (1 + 3 * intervals) * (128u << 10);
    unsigned tables17 = (64u << 10) + ((intervals + 1) / 2) * (3 * (256u << 10));
    return QUEUE_BYTES + SCRATCH_BYTES + (tables16 > tables17 ? tables16 : tables17);
}

static bool verifyCopyEngine(struct Gm206Ce* ce)
{
    struct Gm206Queue* queue = &ce->queue;
    struct Gm206Memory* mem = &queue->fifo->memory;
    uint32_t base = ce->scratch;

    // Share the staging allocation with the startup check. The guard words
    // before, between and after the rectangle must survive the GPU's copy.
    for (unsigned i = 0; i < 32; ++i) {
        mem->write32(mem->bar1.context, base + i * 4, 0x1234fedcu ^ (i * 0x9e3779b9u));
    }
    struct Gm206Surface from = {base + 4, 32, 16, 8, 2, GM206_R5G6B5};
    struct Gm206Surface to = {base + 68, 32, 16, 8, 2, GM206_R5G6B5};
    uint32_t sequence = nextGm206Sequence(queue);
    unsigned count = encodeGm206CeCopy(&from, &to, (struct Gm206Rect){0, 0, 6, 2}, 0, 0, 0, 0,
        queue->fence_va, sequence, ce->commands, sizeof(ce->commands) / sizeof(*ce->commands));
    if (submitGm206Queue(queue, ce->commands, count, sequence) != GM206_COMPLETED) {
        return false;
    }
    for (unsigned i = 0; i < 32; ++i) {
        unsigned source = (i >= 17 && i < 20) || (i >= 21 && i < 24) ? i - 16 : i;
        if (mem->bar1.read32(mem->bar1.context, base + i * 4) != (0x1234fedcu ^ (source * 0x9e3779b9u))) {
            return false;
        }
    }
    return true;
}

bool openGm206Ce(struct Gm206Ce* ce, struct Gm206Fifo* fifo, const struct Gm206Memory* memory,
    struct Gm206VramRange owned, struct Gm206VramRange pixels)
{
    if (!ce || ce->queue.fifo || !fifo || !fifo->owned || !memory ||
        memory->bar1.context != fifo->memory.bar1.context || memory->bar1.read32 != fifo->memory.bar1.read32 ||
        memory->write32 != fifo->memory.write32 || memory->bar1.size != fifo->memory.bar1.size ||
        ((owned.start | owned.size | pixels.start | pixels.size) & 4095) || !pixels.size ||
        owned.start >= memory->bar1.size || owned.size > memory->bar1.size - owned.start ||
        pixels.start >= memory->bar1.size || pixels.size > memory->bar1.size - pixels.start ||
        owned.size < sizeGm206Ce(memory->bar1.size)) {
        return false;
    }
    struct Span private = {owned.start, owned.start + owned.size};
    struct Span visible = {pixels.start, pixels.start + pixels.size};
    struct Span user = {fifo->userd, (uint64_t)fifo->userd + 4096};
    if (overlaps(visible, private) || overlaps(user, visible) || overlaps(user, private)) {
        return false;
    }
    struct Gm206CeRoute route;
    if (!findGm206Ce(&fifo->io.registers, &route)) {
        return false;
    }
    unsigned shift = gm206VmBigPageShift(&fifo->io.registers);
    if (!shift) {
        return false;
    }
    uint32_t pages = owned.start;
    ce->scratch = pages + QUEUE_BYTES;
    uint32_t directory = ce->scratch + SCRATCH_BYTES;
    struct Gm206VmMapping drawing = {pixels.start, pixels.start, pixels.size, false, GM206_PITCH};
    struct Gm206VmMapping push = {pages + 8192, pages + 8192, QUEUE_BYTES - 8192 + SCRATCH_BYTES, false, GM206_PITCH};
    struct Gm206VmMapping maps[] = {
        drawing, push, {GM206_COLOR_VA + pixels.start, pixels.start, pixels.size, false, GM206_BLOCK},
        {GM206_Z16_VA + pixels.start, pixels.start, pixels.size, false, GM206_Z16}
    };
    if (push.va < drawing.va) {
        maps[0] = push;
        maps[1] = drawing;
    }
    struct Gm206Vm vm;
    if (!buildGm206Vm(memory, directory, private.end - directory, shift, maps, sizeof(maps) / sizeof(maps[0]), &vm) ||
        !openGm206Queue(&ce->queue, fifo, &vm, pages, push.va, route.runlist, route.pbdma, route.reset_bit, 0)) {
        return false;
    }
    ce->engine = route.engine;
    if (!verifyCopyEngine(ce)) {
        closeGm206Ce(ce);
        return false;
    }
    ce->head = 0;
    ce->count = 0;
    for (unsigned i = 0; i < GM206_CE_PACKET_SLOTS; ++i) {
        ce->slots[i].uploaded = 0;
    }
    ce->pixels = pixels;
    return true;
}

static bool drawable(const struct Gm206Ce* ce, const struct Gm206Surface* surface)
{
    return surface && surface->address >= ce->pixels.start &&
        surface->address < ce->pixels.start + ce->pixels.size &&
        surface->bytes <= ce->pixels.start + ce->pixels.size - surface->address;
}

static uint32_t fenceOffset(unsigned index)
{
    return (index + 1) * 16;
}

static unsigned nextSlot(const struct Gm206Ce* ce)
{
    return (ce->head + ce->count) % GM206_CE_PACKET_SLOTS;
}

static bool retireHead(struct Gm206Queue* queue, const struct Gm206PacketSlot* slots,
    unsigned capacity, unsigned* head, unsigned* count)
{
    struct Gm206Fifo* fifo = queue->fifo;
    unsigned index = *head;
    unsigned remaining = 2000000;
    unsigned delay = 4;

    for (unsigned poll = 0; remaining; ++poll) {
        if (completedGm206Packet(queue, &slots[index], queue->fence + fenceOffset(index))) {
            *head = (index + 1) % capacity;
            --*count;
            queue->stalled = false;
            return true;
        }

        if (poll >= 16) {
            unsigned interval = remaining < delay ? remaining : delay;
            fifo->io.delay(fifo->io.timer, interval);
            remaining -= interval;
            delay = delay < 50 ? 2 * delay : 100;
        }
    }

    queue->stalled = true;
    return false;
}

static bool drainCopyPackets(struct Gm206Queue* queue, struct Gm206PacketSlot* slots,
    unsigned capacity, unsigned* head, unsigned* count)
{
    while (*count) {
        if (!retireHead(queue, slots, capacity, head, count)) {
            return false;
        }
    }

    return drainGm206Queue(queue);
}

bool drainGm206Ce(struct Gm206Ce* ce)
{
    return drainCopyPackets(&ce->queue, ce->slots, GM206_CE_PACKET_SLOTS, &ce->head, &ce->count);
}

static enum Gm206Submit submit(struct Gm206Ce* ce, unsigned count, uint32_t sequence, bool defer)
{
    struct Gm206Queue* queue = &ce->queue;
    if (!count) {
        return GM206_NOT_SUBMITTED;
    }
    if (!defer) {
        return drainGm206Ce(ce) ? submitGm206Queue(queue, ce->commands, count, sequence) : GM206_IN_FLIGHT;
    }

    // Every launch is non-pipelined. The CE processes commands in FIFO
    // order, including ones that reuse the same overlapping-copy scratch.
    unsigned index = nextSlot(ce);
    if (ce->count == GM206_CE_PACKET_SLOTS &&
        !retireHead(queue, ce->slots, GM206_CE_PACKET_SLOTS, &ce->head, &ce->count)) {
        return GM206_NOT_SUBMITTED;
    }

    unsigned offset = (index + 1) * 4096;
    if (!enqueueGm206Packet(queue, &ce->slots[index], queue->fence + offset,
            queue->fence_va + offset, queue->fence + fenceOffset(index), ce->commands, count, sequence)) {
        return GM206_NOT_SUBMITTED;
    }

    ++ce->count;
    return GM206_IN_FLIGHT;
}

static enum Gm206Submit issueCopy(struct Gm206Ce* ce, const struct Gm206Surface* src,
    const struct Gm206Surface* dst, struct Gm206Rect rect, unsigned x, unsigned y, bool defer)
{
    if (ce && ce->queue.stalled) {
        return defer ? GM206_NOT_SUBMITTED : GM206_IN_FLIGHT;
    }
    if (!ce || !ce->queue.bound || !drawable(ce, src) || !drawable(ce, dst)) {
        return GM206_NOT_SUBMITTED;
    }
    uint32_t seq = nextGm206Sequence(&ce->queue);
    uint64_t fence = ce->queue.fence_va + (defer ? fenceOffset(nextSlot(ce)) : 0);
    size_t count = encodeGm206CeCopy(src, dst, rect, x, y, ce->scratch, SCRATCH_BYTES, fence,
        seq, ce->commands, sizeof(ce->commands) / sizeof(*ce->commands));
    return submit(ce, count, seq, defer);
}

static enum Gm206Submit issueFill(struct Gm206Ce* ce, const struct Gm206Surface* dst,
    struct Gm206Rect rect, uint32_t pen, bool defer)
{
    unsigned cpp = dst ? pixelBytes(dst->format) : 0;
    if (!cpp) {
        return GM206_NOT_SUBMITTED;
    }
    struct Span area;
    if (!pixels(dst, rect.x, rect.y, rect.width, rect.height, cpp, &area) ||
        ((area.start | dst->pitch) & (cpp - 1))) {
        return GM206_NOT_SUBMITTED;
    }

    struct Gm206Queue* queue = &ce->queue;
    uint32_t seq = nextGm206Sequence(queue);
    uint64_t fence = queue->fence_va + (defer ? fenceOffset(nextSlot(ce)) : 0);
    uint32_t* p = ce->commands;
    *p++ = method(0, 1);
    *p++ = GM206_CE_CLASS;
    *p++ = method(0x0240, 3);
    *p++ = fence >> 32;
    *p++ = (uint32_t)fence;
    *p++ = seq;
    *p++ = method(0x0704, 2);
    *p++ = cpp == 1 ? (uint8_t)pen : cpp == 2 ? __builtin_bswap16((uint16_t)pen) : __builtin_bswap32(pen);
    *p++ = ((cpp - 1) << 16) | 5; // One component per pixel, sourced entirely from CONST_B.
    *p++ = method(0x0408, 6);
    *p++ = area.start >> 32;
    *p++ = (uint32_t)area.start;
    *p++ = dst->pitch;
    *p++ = dst->pitch;
    *p++ = rect.width; // With remapping enabled, line length is in pixels.
    *p++ = rect.height;
    *p++ = method(0x0300, 1);
    *p++ = 0x78e; // Pitched multiline, constant remap, flush and one-word release.
    return submit(ce, p - ce->commands, seq, defer);
}

static enum Gm206Submit fill(struct Gm206Ce* ce, const struct Gm206Surface* dst,
    struct Gm206Rect rect, uint32_t pen, bool defer)
{
    if (ce && ce->queue.stalled) {
        return defer ? GM206_NOT_SUBMITTED : GM206_IN_FLIGHT;
    }
    if (!ce || !ce->queue.bound || !drawable(ce, dst)) {
        return GM206_NOT_SUBMITTED;
    }
    return issueFill(ce, dst, rect, pen, defer);
}

enum Gm206Submit copyGm206Ce(struct Gm206Ce* ce, const struct Gm206Surface* src,
    const struct Gm206Surface* dst, struct Gm206Rect rect, unsigned x, unsigned y)
{
    return issueCopy(ce, src, dst, rect, x, y, false);
}

enum Gm206Submit deferGm206CeCopy(struct Gm206Ce* ce, const struct Gm206Surface* src,
    const struct Gm206Surface* dst, struct Gm206Rect rect, unsigned x, unsigned y)
{
    return issueCopy(ce, src, dst, rect, x, y, true);
}

enum Gm206Submit fillGm206Ce(struct Gm206Ce* ce, const struct Gm206Surface* dst,
    struct Gm206Rect rect, uint32_t pen)
{
    return fill(ce, dst, rect, pen, false);
}

enum Gm206Submit deferGm206CeFill(struct Gm206Ce* ce, const struct Gm206Surface* dst,
    struct Gm206Rect rect, uint32_t pen)
{
    return fill(ce, dst, rect, pen, true);
}

bool verifyGm206CeFill(struct Gm206Ce* ce)
{
    if (!ce || !ce->queue.bound || ce->queue.stalled) {
        return false;
    }
    struct Gm206Memory* mem = &ce->queue.fifo->memory;
    const unsigned base = ce->scratch;
    for (unsigned cpp = 1; cpp <= 4; cpp *= 2) {
        unsigned pitch = 8 * cpp;
        struct Gm206Surface dst = {base, 3 * pitch, pitch, 8, 3,
            cpp == 1 ? GM206_I8 : cpp == 2 ? GM206_R5G6B5 : GM206_A8R8G8B8};
        const uint32_t sentinel = 0x6da37b91;
        for (unsigned offset = 0; offset < dst.bytes; offset += 4) {
            mem->write32(mem->bar1.context, base + offset, sentinel);
        }
        // Odd origin and width leave guards on both sides of each pitch.
        struct Gm206Rect rect = {1, 1, 5, 2};
        uint32_t pen = cpp == 2 ? 0x1af8 : 0x4ca773d1;
        if (issueFill(ce, &dst, rect, pen, false) != GM206_COMPLETED) {
            return false;
        }
        for (unsigned i = 0; i < dst.bytes; i += 4) {
            uint32_t expected = 0;
            for (unsigned j = 0; j < 4; ++j) {
                unsigned pos = i + j;
                unsigned x = pos % pitch / cpp;
                uint32_t byte = (sentinel >> (8 * j)) & 255;
                if (pos >= pitch && x >= 1 && x < 6) {
                    byte = (pen >> (8 * (cpp - 1 - pos % cpp))) & 255;
                }
                expected |= byte << (8 * j);
            }
            if (mem->bar1.read32(mem->bar1.context, base + i) != expected) {
                return false;
            }
        }
    }
    return true;
}

bool closeGm206CopyPackets(struct Gm206Queue* queue, struct Gm206PacketSlot* slots,
    unsigned capacity, unsigned* head, unsigned* count, unsigned engine)
{
    if (!queue->fifo) {
        return true;
    }
    if (!drainCopyPackets(queue, slots, capacity, head, count)) {
        if (!abortGm206CopyQueue(queue, engine)) {
            return false;
        }
        *head = 0;
        *count = 0;
        return true;
    }
    return closeGm206Queue(queue);
}

bool closeGm206Ce(struct Gm206Ce* ce)
{
    return !ce || closeGm206CopyPackets(&ce->queue, ce->slots, GM206_CE_PACKET_SLOTS, &ce->head, &ce->count, ce->engine);
}
