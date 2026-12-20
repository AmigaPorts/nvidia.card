/* SPDX-License-Identifier: MIT */
/* Copyright 2012, 2018 Red Hat Inc. See COPYING.MIT.
 * GM206 LUT, head and SOR programming follows Nouveau dispnv50/head907d.c
 * and nvkm/engine/disp/nv50.c at fe6ff8d5d675 and NVIDIA's NV957D class. */
#include "gm206_output.h"

static unsigned linearLevel(unsigned index)
{
    unsigned sample = index == 256 ? 255 : index;
    return 0x6000 + (sample * 0x3fff + 127) / 255;
}

bool writeGm206LinearLut(volatile uint8_t* dst, unsigned bytes)
{
    if (!dst || bytes < GM206_LINEAR_LUT_BYTES) {
        return false;
    }

    // The interpolator fetches a 257th entry, equal to the final white sample.
    for (unsigned i = 0; i <= 256; ++i) {
        unsigned level = linearLevel(i);
        for (unsigned c = 0; c < 3; ++c) {
            *dst++ = level;
            *dst++ = level >> 8;
        }
        *dst++ = 0;
        *dst++ = 0;
    }
    return true;
}

int checkGm206LinearLut(const struct Gm206Output* output, uint16_t rgb[3])
{
    const struct Gm206Channel* ch = output ? output->ch : NULL;
    if (!ch || !ch->owned || !ch->bar1.read32 || !rgb || ch->pixels > ch->bar1.size ||
        ch->dma_base >= ch->pixels || output->lut_offset < 4 || (output->lut_offset & 255) ||
        output->lut_offset > ch->pixels - ch->dma_base ||
        GM206_LINEAR_LUT_BYTES > ch->pixels - ch->dma_base - output->lut_offset) {
        return -1;
    }

    uint32_t base = ch->dma_base + output->lut_offset;
    for (unsigned i = 0; i <= 256; ++i) {
        uint32_t offset = base + 8 * i;
        uint32_t rg = ch->bar1.read32(ch->bar1.context, offset);
        uint16_t b = ch->bar1.read32(ch->bar1.context, offset + 4);
        uint32_t level = linearLevel(i);
        if (rg != (level | (level << 16)) || b != level) {
            rgb[0] = rg;
            rgb[1] = rg >> 16;
            rgb[2] = b;
            return i;
        }
    }
    return 257;
}

static void emitWord(uint8_t** buffer, uint32_t word)
{
    for (unsigned i = 0; i < 4; ++i) {
        *(*buffer)++ = word >> (8 * i);
    }
}

static void headMethod(uint8_t** buffer, unsigned head, unsigned method, uint32_t value)
{
    emitWord(buffer, (1u << 18) | (method + head * 0x300));
    emitWord(buffer, value);
}

static bool waitClear(const struct Gm206HdmiIo* io, unsigned reg, uint32_t mask, uint32_t* value)
{
    for (unsigned i = 0; i < 20000; ++i) {
        *value = io->registers.read32(io->registers.context, reg);
        if (*value == UINT32_MAX) {
            return false;
        }
        if (!(*value & mask)) {
            return true;
        }
        io->delay(io->timer, 100);
    }
    return false;
}

static bool powerSor(struct Gm206Output* output, bool enable)
{
    const struct Gm206HdmiIo* io = &output->display;
    unsigned base = 0x61c000 + output->binding.sor * 0x800;
    uint32_t value;
    if (!io->registers.read32 || !io->write32 || !io->delay || io->registers.size < base + 0x34 ||
        !waitClear(io, base + 4, 0x80000000, &value)) {
        return false;
    }

    io->write32(io->registers.context, base + 4, (value & ~1u) | 0x80000000 | enable);
    if (!waitClear(io, base + 4, 0x80000000, &value) || (value & 1) != (unsigned)enable ||
        !waitClear(io, base + 0x30, 0x10000000, &value)) {
        return false;
    }
    output->powered = enable;
    return true;
}

static bool validOutput(const struct Gm206Output* output)
{
    return output && output->ch && output->ch->owned && !output->ch->failed && output->port.pads &&
        output->binding.links && output->binding.sor < GM206_MAX_SORS && output->head < NVIDIA_MAX_HEADS;
}

static void lutMethods(uint8_t** p, const struct Gm206Output* output, bool enabled)
{
    unsigned head = output->head;
    // 257-entry, unity-range interpolation for RGB output.
    headMethod(p, head, 0x448, enabled ? 0x87000000 : 0);
    if (enabled) {
        headMethod(p, head, 0x44c, output->lut_offset >> 8);
    }
    headMethod(p, head, 0x45c, enabled ? GM206_SCANOUT_HANDLE : 0);
}

// NV957D uses the base LUT for indexed scanout. Leave the linear output
// LUT in place for every format, including direct-colour screens.
static void paletteMethods(uint8_t** p, unsigned head, uint32_t offset)
{
    headMethod(p, head, 0x440, offset ? 0x87000000 : 0);
    if (offset) {
        headMethod(p, head, 0x444, offset >> 8);
    }
}

static bool validMemory(const struct Gm206Output* output, const struct Gm206Surface* surface)
{
    const struct Gm206Channel* ch = output->ch;
    if (ch->pixels < ch->dma_base) {
        return false;
    }
    uint64_t first = ch->pixels - ch->dma_base;
    uint64_t end = first + ch->pixel_bytes;
    return output->lut_offset >= 4 && !(output->lut_offset & 255) && output->lut_offset <= first &&
        GM206_LINEAR_LUT_BYTES <= first - output->lut_offset && surface->address >= first && surface->address < end &&
        surface->bytes <= end - surface->address;
}

static bool submit(struct Gm206Output* output, const uint8_t* commands, unsigned bytes,
    const struct Gm206TmdsMode* pending)
{
    return submitGm206Channel(output->ch, commands, bytes, &output->firmware_io, output->rom, output->rom_size,
        output->head, output->attached ? &output->armed : NULL, pending);
}

bool setGm206Palette(struct Gm206Output* output, const uint8_t rgb[256 * 3])
{
    if (!output || !rgb || !output->ch) {
        return false;
    }

    struct Gm206Channel* ch = output->ch;
    // Alternate aligned tables. An UPDATE must finish before the previously
    // selected table can be reused, even during palette cycling.
    enum { FIRST = 3072, SECOND = 5632 };
    _Static_assert(SECOND + GM206_LINEAR_LUT_BYTES <= GM206_HEAD_BYTES, "palette storage");
    if (!ch->owned || ch->failed || !ch->write_vram || ch->pixels > ch->bar1.size ||
        ch->dma_base > ch->pixels || ch->pixels - ch->dma_base < GM206_HEAD_BYTES ||
        output->lut_offset > FIRST - GM206_LINEAR_LUT_BYTES) {
        return false;
    }

    uint32_t offset = output->palette_offset == FIRST ? SECOND : FIRST;
    uint32_t address = ch->dma_base + offset;
    for (unsigned i = 0; i <= 256; ++i) {
        const uint8_t* color = rgb + 3 * (i == 256 ? 255 : i);
        uint32_t red = linearLevel(color[0]);
        uint32_t green = linearLevel(color[1]);
        ch->write_vram(ch->bar1.context, address, red | (green << 16));
        ch->write_vram(ch->bar1.context, address + 4, linearLevel(color[2]));
        address += 8;
    }

    if (output->attached && output->visible && output->surface.format == GM206_I8) {
        uint8_t methods[2 * 8];
        uint8_t* p = methods;
        paletteMethods(&p, output->head, offset);
        if (!submit(output, methods, sizeof(methods), &output->armed)) {
            return false;
        }
    }

    output->palette_offset = offset;
    return true;
}

static bool sameTiming(const struct NvidiaMode* a, const struct NvidiaMode* b)
{
    return a->width == b->width && a->height == b->height && a->htotal == b->htotal && a->vtotal == b->vtotal &&
        a->hsync_start == b->hsync_start && a->hsync_end == b->hsync_end && a->vsync_start == b->vsync_start &&
        a->vsync_end == b->vsync_end && a->pixel_clock_hz == b->pixel_clock_hz && a->output_depth == b->output_depth &&
        a->negative_hsync == b->negative_hsync && a->negative_vsync == b->negative_vsync;
}

static bool updateScanout(struct Gm206Output* output, const struct Gm206Surface* surface,
    struct Gm206Rect viewport, bool visible)
{
    uint8_t methods[GM206_SURFACE_COMMAND_BYTES + 5 * 8];
    uint8_t* p = methods;
    if (!encodeGm206Scanout(output->head, GM206_SCANOUT_HANDLE, surface, viewport, p, GM206_SURFACE_COMMAND_BYTES)) {
        return false;
    }

    if (visible) {
        p += GM206_SURFACE_COMMAND_BYTES;
    } else if (output->visible) {
        headMethod(&p, output->head, 0x474, 0);
    }
    bool indexed = visible && surface->format == GM206_I8;
    if (indexed != (output->visible && output->surface.format == GM206_I8)) {
        paletteMethods(&p, output->head, indexed ? output->palette_offset : 0);
    }
    if (visible != output->visible) {
        lutMethods(&p, output, visible);
    }
    if (p != methods && !submit(output, methods, p - methods, &output->armed)) {
        return false;
    }

    output->surface = *surface;
    output->viewport = viewport;
    output->visible = visible;
    return true;
}

static bool startDp(struct Gm206Output* output, const struct Gm206TmdsMode* mode)
{
    const struct Gm206DpLink* dp = &mode->dp;
    const struct Gm206HdmiIo* io = &output->display;
    if (dp->power_control) {
        uint8_t power = 1;
        if (!gm206Aux(io, dp->aux, 8, 0x600, &power, 1)) {
            return false;
        }
        io->delay(io->timer, 1000);
    }

    const unsigned steps[] = {dp->spread, dp->before, dp->configure};
    for (unsigned i = 0; i < sizeof(steps) / sizeof(*steps); ++i) {
        if (!runGm206TmdsScript(output->rom, output->rom_size, steps[i], &mode->target, &output->firmware_io)) {
            return false;
        }
    }

    bool trained = trainGm206Dp(io, output->rom, output->rom_size, mode->target.sor, dp);
    return runGm206TmdsScript(output->rom, output->rom_size, dp->after, &mode->target, &output->firmware_io) && trained;
}

bool setGm206Output(struct Gm206Output* output, const struct NvidiaMode* mode,
    const struct Gm206Surface* surface, struct Gm206Rect viewport, bool visible)
{
    if (!validOutput(output) || !mode || !surface || mode->width != viewport.width ||
        mode->height != viewport.height || !validMemory(output, surface) ||
        (surface->format == GM206_I8 && !output->palette_offset)) {
        return false;
    }
    if (output->attached && sameTiming(&output->mode, mode)) {
        return updateScanout(output, surface, viewport, visible);
    }

    struct Gm206DisplayDirectory directory;
    struct Gm206SorRoute route;
    struct Gm206TmdsMode pending;
    if (!readGm206DisplayDirectory(output->rom, output->rom_size, &directory) ||
        readGm206SorRoute(&output->display.registers, &output->port, &route) != GM206_ROUTE_ASSIGNED ||
        route.sor != output->binding.sor) {
        return false;
    }

    if (output->port.native_dp) {
        if (route.links != 1 || !prepareGm206DpMode(output->rom, &directory, &output->port, output->head,
                route.sor, mode->pixel_clock_hz, mode->width, mode->htotal, &output->display, &pending)) {
            return false;
        }
    } else if (!prepareGm206TmdsMode(output->rom, &directory, &output->port, output->head, route.sor,
                   route.links & 1 ? 1 : 2, mode->pixel_clock_hz, &pending)) {
        return false;
    }

    uint8_t methods[GM206_MODE_COMMAND_BYTES + GM206_SURFACE_COMMAND_BYTES + GM206_SOR_COMMAND_BYTES + 7 * 8];
    uint8_t* p = methods;
    struct NvidiaMode resolved = *mode;
    resolved.pixel_clock_hz = pending.clock.hz;
    if (!encodeGm206Mode(output->head, &resolved, p, GM206_MODE_COMMAND_BYTES)) {
        return false;
    }
    p += GM206_MODE_COMMAND_BYTES;
    if (!encodeGm206Scanout(output->head, GM206_SCANOUT_HANDLE, surface, viewport, p, GM206_SURFACE_COMMAND_BYTES)) {
        return false;
    }
    if (visible) {
        p += GM206_SURFACE_COMMAND_BYTES;
    } else {
        headMethod(&p, output->head, 0x474, 0);
    }
    if (surface->format == GM206_I8 || output->surface.format == GM206_I8) {
        paletteMethods(&p, output->head, visible && surface->format == GM206_I8 ? output->palette_offset : 0);
    }
    lutMethods(&p, output, visible);
    // At zero hue the chroma cosine gain is unity (1.0 in s1.10).
    headMethod(&p, output->head, 0x498, 0x400u << 8);
    headMethod(&p, output->head, 0x4a0, 0); // Unmodified 8-bit RGB output.

    if (output->port.native_dp) {
        // NV957D SET_CONTROL_OUTPUT_RESOURCE, single-stream DisplayPort A.
        emitWord(&p, (1u << 18) | (0x0200 + 0x20 * route.sor));
        emitWord(&p, (8u << 8) | (1u << output->head));
    } else {
        if (!encodeGm206TmdsOutput(route.sor, output->head, pending.target.link, true, p, GM206_SOR_COMMAND_BYTES)) {
            return false;
        }
        p += GM206_SOR_COMMAND_BYTES;
    }

    if (output->cold_init) {
        struct Gm206ScriptTarget pad = pending.target;
        pad.sor = __builtin_ctz((unsigned)output->port.pads);
        pad.link = output->port.links == 2 ? 2 : 1;
        if (!runGm206TmdsScript(output->rom, directory.legacy_size, pending.scripts.init, &pad, &output->firmware_io)) {
            return false;
        }
        output->cold_init = false;
    }
    if (pending.dp.rate && output->attached && !blankGm206Output(output)) {
        return false;
    }
    if (!output->powered && !powerSor(output, true)) {
        return false;
    }
    if (pending.dp.rate && !startDp(output, &pending)) {
        stopGm206Dp(&output->display, route.sor);
        runGm206TmdsScript(output->rom, output->rom_size, pending.dp.disable, &pending.target, &output->firmware_io);
        powerSor(output, false);
        return false;
    }
    if (!disableGm206Audio(&output->display, output->head, output->binding.sor, &output->audio) ||
        !submit(output, methods, p - methods, &pending)) {
        return false;
    }
    output->mode = *mode;
    output->armed = pending;
    output->surface = *surface;
    output->viewport = viewport;
    output->attached = true;
    output->visible = visible;
    return enableGm206Audio(&output->display, output->head, output->binding.sor, &resolved, &output->audio);
}

bool displayGm206Output(struct Gm206Output* output, bool visible)
{
    if (!validOutput(output)) {
        return false;
    }
    if (!output->attached || output->visible == visible) {
        return true;
    }

    return updateScanout(output, &output->surface, output->viewport, visible);
}

bool blankGm206Output(struct Gm206Output* output)
{
    if (!validOutput(output)) {
        return false;
    }
    if (!disableGm206Audio(&output->display, output->head, output->binding.sor, &output->audio)) {
        return false;
    }
    if (output->attached) {
        uint8_t methods[4 * 8 + GM206_SOR_COMMAND_BYTES];
        uint8_t* p = methods;
        headMethod(&p, output->head, 0x474, 0);
        if (output->surface.format == GM206_I8) {
            paletteMethods(&p, output->head, 0);
        }
        lutMethods(&p, output, false);
        if (!encodeGm206TmdsOutput(output->binding.sor, output->head, output->armed.target.link,
                false, p, GM206_SOR_COMMAND_BYTES) || !submit(output, methods, p - methods + GM206_SOR_COMMAND_BYTES, NULL)) {
            return false;
        }
        output->attached = false;
        output->visible = false;
    }
    if (output->armed.dp.rate) {
        if (!stopGm206Dp(&output->display, output->binding.sor) ||
            !runGm206TmdsScript(output->rom, output->rom_size, output->armed.dp.disable,
                &output->armed.target, &output->firmware_io)) {
            return false;
        }
        output->armed.dp.rate = 0;
    }
    return !output->powered || powerSor(output, false);
}
