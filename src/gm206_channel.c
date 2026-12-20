/* SPDX-License-Identifier: MIT
 * Copyright 2011, 2012, 2019 Red Hat Inc. See COPYING.MIT.
 * Display DMA ring and channel sequencing follow MIT Nouveau dispnv50/disp.c
 * and nvkm/engine/disp/coregf119.c (AROS 3793aef); WPR layout follows
 * nvkm/subdev/acr/gm200.c (Linux fe6ff8d5d675c017).
 */
#include "gm206_channel.h"
#include "display_mode.h"
#include "post.h"

enum {
    BAR_FLUSH = 0x070000,
    WPR_SELECT = 0x100cd4,
    INSTANCE = 0x610010,
    CHANNEL_ERROR = 0x61009c,
    SUPERVISOR = 0x6100ac,
    CONTROL = 0x610490,
    PUSH_BUFFER = 0x610494,
    PUSH_LIMIT = 0x610498,
    PUSH_FETCH = 0x61049c,
    PUT = 0x640000,
    GET = 0x640004,
    RING_BYTES = 4096,
    INSTANCE_ALIGN = 65536
};

static uint32_t readReg(const struct Gm206HdmiIo* io, uint32_t reg)
{
    return io->registers.read32(io->registers.context, reg);
}

static void writeReg(const struct Gm206HdmiIo* io, uint32_t reg, uint32_t value)
{
    io->write32(io->registers.context, reg, value);
}

static bool waitReg(const struct Gm206HdmiIo* io, uint32_t reg, uint32_t mask, uint32_t expected)
{
    for (unsigned i = 0; i < 20000; i++) {
        uint32_t value = readReg(io, reg);
        if (value == UINT32_MAX) {
            return false;
        }
        if ((value & mask) == expected) {
            return true;
        }
        io->delay(io->timer, 100);
    }
    return false;
}

static bool flushVram(const struct Gm206HdmiIo* io)
{
    // BAR1 writes may have reached the PCI device before the display DMA
    // fetcher can see them. Drain the GPU's BAR write cache before PUT.
    writeReg(io, BAR_FLUSH, 1);
    return waitReg(io, BAR_FLUSH, 2, 0);
}

bool readGm206Wpr(const struct Gm206HdmiIo* io, uint64_t* first, uint64_t* end)
{
    uint32_t saved = readReg(io, WPR_SELECT);
    if (saved == UINT32_MAX) {
        return false;
    }

    writeReg(io, WPR_SELECT, 2);
    uint32_t low = readReg(io, WPR_SELECT);
    writeReg(io, WPR_SELECT, 3);
    uint32_t high = readReg(io, WPR_SELECT);
    writeReg(io, WPR_SELECT, saved & 0xff);

    if (low == UINT32_MAX || high == UINT32_MAX || readReg(io, WPR_SELECT) != saved) {
        return false;
    }
    *first = (uint64_t)(low & 0xffffff00) << 8;
    *end = ((uint64_t)(high & 0xffffff00) << 8) + 0x20000;
    return true;
}

static struct Gm206VramRange alignedRange(uint64_t first, uint64_t end)
{
    first = (first + INSTANCE_ALIGN - 1) & ~(uint64_t)(INSTANCE_ALIGN - 1);
    end &= ~UINT64_C(4095);
    return (struct Gm206VramRange){first, end > first ? end - first : 0};
}

bool findGm206VramRange(const struct Gm206HdmiIo* io, struct Gm206VramRange owned,
    uint32_t aperture_bytes, struct Gm206VramRange* range)
{
    struct Gm206Vram vram;
    uint64_t wpr_start, wpr_end;
    if (!owned.size || owned.size > UINT64_MAX - owned.start ||
        !readGm206Vram(&io->registers, &vram) || !readGm206Wpr(io, &wpr_start, &wpr_end)) {
        return false;
    }

    uint64_t start = owned.start > vram.normal.start ? owned.start : vram.normal.start;
    uint64_t end = owned.start + owned.size;
    uint64_t normal_end = vram.normal.start + vram.normal.size;
    if (end > normal_end) {
        end = normal_end;
    }
    if (end > aperture_bytes) {
        end = aperture_bytes;
    }
    if (start >= end) {
        return false;
    }

    if (wpr_start < wpr_end && wpr_start < end && wpr_end > start) {
        struct Gm206VramRange lower = alignedRange(start, wpr_start);
        struct Gm206VramRange upper = alignedRange(wpr_end, end);
        *range = lower.size >= upper.size ? lower : upper;
    } else {
        *range = alignedRange(start, end);
    }
    return range->size >= 2 * INSTANCE_ALIGN + GM206_HEAD_BYTES + 4096;
}

static void writeWords(const struct Gm206Channel* channel, uint32_t offset, const uint8_t* data, unsigned size)
{
    for (unsigned i = 0; i < size; i += 4) {
        uint32_t value = data[i] | (uint32_t)data[i + 1] << 8 | (uint32_t)data[i + 2] << 16 |
            (uint32_t)data[i + 3] << 24;
        channel->write_vram(channel->bar1.context, offset + i, value);
    }
}

bool openGm206Channel(struct Gm206Channel* channel, const struct Gm206HdmiIo* io,
    const struct NvidiaRegisters* bar1, void (*write_vram)(void*, uint32_t, uint32_t),
    struct Gm206VramRange owned, uint8_t* instance_image, size_t image_size)
{
    if (!channel || channel->owned || !io || !io->registers.read32 || !io->write32 || !io->delay ||
        io->registers.size < GET + 4 || !bar1 || !bar1->read32 || !write_vram ||
        !instance_image || image_size < GM206_DISPLAY_INSTANCE_BYTES) {
        return false;
    }

    uint32_t control = readReg(io, CONTROL);
    if ((control & 0x801e0013) || readReg(io, INSTANCE) != 1 || readReg(io, CHANNEL_ERROR) ||
        (readReg(io, SUPERVISOR) & 0x107)) {
        return false;
    }

    struct Gm206VramRange range;
    if (!findGm206VramRange(io, owned, bar1->size, &range)) {
        return false;
    }

    struct Gm206Channel core = {.io = *io, .bar1 = *bar1, .write_vram = write_vram};
    core.instance = range.start;
    core.push = core.instance + INSTANCE_ALIGN;
    core.dma_base = core.push + INSTANCE_ALIGN;
    core.pixels = core.dma_base + GM206_HEAD_BYTES;
    core.pixel_bytes = range.size - 2 * INSTANCE_ALIGN - GM206_HEAD_BYTES;
    core.saved_push = readReg(io, PUSH_BUFFER);
    core.saved_limit = readReg(io, PUSH_LIMIT);
    core.saved_fetch = readReg(io, PUSH_FETCH);
    if (core.saved_push == UINT32_MAX || core.saved_limit == UINT32_MAX || core.saved_fetch == UINT32_MAX ||
        !encodeGm206DisplayInstance(core.dma_base, range.size - 2 * INSTANCE_ALIGN, instance_image, image_size)) {
        return false;
    }

    writeWords(&core, core.instance, instance_image, GM206_DISPLAY_INSTANCE_BYTES);
    core.write_vram(core.bar1.context, core.dma_base, 0);
    if (!flushVram(io)) {
        return false;
    }

    *channel = core;
    channel->owned = true;
    writeReg(io, INSTANCE, (core.instance >> 8) | 9);
    writeReg(io, PUSH_BUFFER, (core.push >> 8) | 1);
    writeReg(io, PUSH_LIMIT, 0x10000);
    writeReg(io, PUSH_FETCH, 1);
    if (readReg(io, INSTANCE) != ((core.instance >> 8) | 9) ||
        readReg(io, PUSH_BUFFER) != ((core.push >> 8) | 1)) {
        channel->failed = true;
        closeGm206Channel(channel);
        return false;
    }
    writeReg(io, CONTROL, control | 0x10);
    writeReg(io, PUT, 0);
    writeReg(io, CONTROL, 0x01000013);
    if (!waitReg(io, CONTROL, 0x80000000, 0) || !waitReg(io, GET, UINT32_MAX, 0) || readReg(io, CHANNEL_ERROR)) {
        channel->failed = true;
        closeGm206Channel(channel);
        return false;
    }
    return true;
}

static uint32_t readNote(void* context, uint32_t offset)
{
    struct Gm206Channel* channel = context;
    return channel->bar1.read32(channel->bar1.context, channel->dma_base + offset);
}

bool submitGm206Channel(struct Gm206Channel* channel, const void* methods, unsigned bytes,
    const struct NvidiaPostIo* firmware_io, const uint8_t* rom, unsigned rom_size, unsigned head,
    const struct Gm206TmdsMode* armed, const struct Gm206TmdsMode* pending)
{
    const unsigned ring_limit = RING_BYTES - 8 * 4;
    if (!channel || !channel->owned || channel->failed || (!methods && bytes) || (bytes & 3) ||
        bytes >= ring_limit - GM206_UPDATE_COMMAND_BYTES || head >= NVIDIA_MAX_HEADS ||
        ((armed || pending) && (!firmware_io || !rom || !rom_size)) ||
        (armed && armed->target.head != head) || (pending && pending->target.head != head)) {
        return false;
    }

    const struct Gm206HdmiIo* io = &channel->io;
    unsigned required = bytes + GM206_UPDATE_COMMAND_BYTES;
    uint8_t update[GM206_UPDATE_COMMAND_BYTES];
    if (!encodeGm206Update(GM206_SCANOUT_HANDLE, 0, update, sizeof(update))) {
        return false;
    }

    // Only one synchronous batch can be in flight on the display channel.
    channel->failed = true;
    if (readReg(io, GET) != channel->put || readReg(io, PUT) != channel->put ||
        readReg(io, CHANNEL_ERROR) || (readReg(io, SUPERVISOR) & 0x107)) {
        return false;
    }

    if (channel->put + required >= ring_limit) {
        channel->write_vram(channel->bar1.context, channel->push + channel->put, 0x20000000);
        if (!flushVram(io)) {
            return false;
        }
        writeReg(io, PUT, 0);
        if (!waitReg(io, GET, UINT32_MAX, 0)) {
            return false;
        }
        channel->put = 0;
    }

    channel->write_vram(channel->bar1.context, channel->dma_base, 0);
    writeWords(channel, channel->push + channel->put, methods, bytes);
    writeWords(channel, channel->push + channel->put + bytes, update, sizeof(update));
    if (!flushVram(io) || readNote(channel, 0) != 0) {
        return false;
    }

    channel->put += required;
    writeReg(io, PUT, channel->put);
    struct NvidiaRegisters notifier = {channel, 4, readNote};
    if (!waitGm206TmdsUpdate(io, &notifier, firmware_io, rom, rom_size, head, armed, pending) ||
        !waitReg(io, GET, UINT32_MAX, channel->put)) {
        return false;
    }
    channel->failed = false;
    return true;
}

bool closeGm206Channel(struct Gm206Channel* channel)
{
    if (!channel) {
        return false;
    }
    if (!channel->owned) {
        return true;
    }

    const struct Gm206HdmiIo* io = &channel->io;
    channel->failed = true;
    uint32_t control = readReg(io, CONTROL);
    if (control == UINT32_MAX) {
        return false;
    }
    writeReg(io, CONTROL, control & ~0x10u);
    control = readReg(io, CONTROL);
    if (control == UINT32_MAX) {
        return false;
    }
    writeReg(io, CONTROL, control & ~3u);
    if (!waitReg(io, CONTROL, 0x801e0013, 0)) {
        return false;
    }

    // Clear only errors generated by this channel, after DMA has stopped.
    uint32_t errors = readReg(io, CHANNEL_ERROR);
    if (errors == UINT32_MAX) {
        return false;
    }
    if (errors & 1) {
        writeReg(io, CHANNEL_ERROR, 1);
        writeReg(io, 0x6101f0, 0x90000000);
    }

    writeReg(io, INSTANCE, 1);
    writeReg(io, PUSH_BUFFER, channel->saved_push);
    writeReg(io, PUSH_LIMIT, channel->saved_limit);
    writeReg(io, PUSH_FETCH, channel->saved_fetch);
    if (readReg(io, INSTANCE) != 1 || readReg(io, PUSH_BUFFER) != channel->saved_push ||
        readReg(io, PUSH_LIMIT) != channel->saved_limit || readReg(io, PUSH_FETCH) != channel->saved_fetch) {
        return false;
    }
    channel->owned = false;
    return true;
}
