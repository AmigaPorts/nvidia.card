/* SPDX-License-Identifier: MIT */
/*
 * Copyright 2017 Red Hat Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: Ben Skeggs <bskeggs@redhat.com>
 *
 * GM206 readback adapted from Nouveau headgf119.c and headnv50.c in AROS
 * 3793aefc6f2d8498b9629eec852e1613cf69f21f. See SOURCES.md.
 * Armed SOR state follows Red Hat's MIT-licensed gf119_sor_state and
 * gf119_sor_cnt in Nouveau gf119.c, revision fe6ff8d5d675.
 * Copyright 2012 Red Hat Inc.
 * Firmware POST detection follows gf100_devinit_preinit and gm107_devinit_disable
 * from the same revision. Copyright 2013 Red Hat Inc.
 */
#include "gm206.h"
#include "vga.h"

#define GM206_CHIPSET 0x126
#define HEAD_STATE_BASE 0x640400
#define HEAD_STATE_STRIDE 0x300
#define HEAD_POSITION_BASE 0x616340
#define HEAD_POSITION_STRIDE 0x800
#define HEAD_STATE_LAST (HEAD_STATE_BASE + (NVIDIA_MAX_HEADS - 1) * HEAD_STATE_STRIDE + 0x50)

static uint32_t readRegister(const struct NvidiaRegisters* registers, uint32_t offset)
{
    return registers->read32(registers->context, offset);
}

enum Gm206PostState readGm206PostState(const struct NvidiaRegisters* registers,
    uint8_t (*read8)(void*, uint32_t), void (*write8)(void*, uint32_t, uint8_t), struct Gm206PostInfo* info)
{
    if (!info) {
        return GM206_POST_UNKNOWN;
    }
    *info = (struct Gm206PostInfo){.scratch = UINT32_MAX};

    if (!registers || !registers->read32 || registers->size < 0x022410 ||
        ((readRegister(registers, 0) >> 20) & 0x1ff) != GM206_CHIPSET) {
        return GM206_POST_UNKNOWN;
    }
    info->scratch = readRegister(registers, 0x02240c);
    if (info->scratch == UINT32_MAX) {
        return GM206_POST_UNKNOWN;
    }
    if (info->scratch & 2) {
        return GM206_POST_COMPLETE;
    }

    // A fused-off display has no VGA registers. Its DEVINIT marker is definitive.
    uint32_t disabled = readRegister(registers, 0x021c04);
    if (disabled == UINT32_MAX) {
        return GM206_POST_UNKNOWN;
    }
    if (disabled & 1) {
        return GM206_POST_REQUIRED;
    }

    if (registers->size <= NVIDIA_VGA_CRTC_DATA ||
        !readNvidiaBootCrtc(registers->context, read8, write8, &info->cr00, &info->cr1a)) {
        return GM206_POST_UNKNOWN;
    }

    info->crtc_read = true;
    return info->cr00 || info->cr1a ? GM206_POST_COMPLETE : GM206_POST_REQUIRED;
}

enum NvidiaDisplayResult readGm206Display(const struct NvidiaRegisters* registers, struct NvidiaDisplay* display)
{
    if (!registers || !registers->read32 || !display || registers->size < HEAD_STATE_LAST + 4) {
        return NVIDIA_DISPLAY_BAD_MAPPING;
    }
    struct NvidiaDisplay result = {0};
    result.boot0 = readRegister(registers, 0);
    if (((result.boot0 >> 20) & 0x1ff) != GM206_CHIPSET) {
        return NVIDIA_DISPLAY_UNSUPPORTED_CHIP;
    }
    result.head_count = readRegister(registers, 0x022448);
    uint32_t resources = readRegister(registers, 0x612004);
    result.head_mask = resources & 15;
    if (!result.head_count || result.head_count > NVIDIA_MAX_HEADS || (result.head_mask >> result.head_count)) {
        return NVIDIA_DISPLAY_BAD_HEADS;
    }
    result.sor_mask = (resources >> 8) & 0xff;
    for (unsigned i = 0; i < GM206_MAX_SORS; ++i) {
        if (result.sor_mask & (1U << i)) {
            uint32_t control = readRegister(registers, 0x640200 + i * 0x20);
            result.sors[i].heads = control & 15;
            result.sors[i].protocol = (control >> 8) & 15;
        }
    }

    for (unsigned i = 0; i < result.head_count; ++i) {
        if (!(result.head_mask & (1U << i))) {
            continue;
        }
        uint32_t base = HEAD_STATE_BASE + i * HEAD_STATE_STRIDE;
        struct NvidiaHead* head = &result.heads[i];
        head->output = readRegister(registers, base + 0x04);
        head->control = readRegister(registers, base + 0x08);
        uint32_t value = readRegister(registers, base + 0x14);
        head->htotal = value;
        head->vtotal = value >> 16;
        value = readRegister(registers, base + 0x18);
        head->hsync_end = value;
        head->vsync_end = value >> 16;
        value = readRegister(registers, base + 0x1c);
        head->hblank_end = value;
        head->vblank_end = value >> 16;
        value = readRegister(registers, base + 0x20);
        head->hblank_start = value;
        head->vblank_start = value >> 16;
        head->pixel_clock_hz = readRegister(registers, base + 0x50);

        // Reading VLINE latches HLINE. Preserve the hardware read order.
        base = HEAD_POSITION_BASE + i * HEAD_POSITION_STRIDE;
        head->vline = readRegister(registers, base);
        head->hline = readRegister(registers, base + 4);
    }
    *display = result;
    return NVIDIA_DISPLAY_OK;
}

bool validNvidiaTiming(const struct NvidiaHead* head)
{
    return head && head->pixel_clock_hz && head->pixel_clock_hz != UINT32_MAX && head->htotal && head->vtotal &&
        head->hsync_end <= head->hblank_end && head->vsync_end <= head->vblank_end &&
        head->hblank_end < head->hblank_start && head->vblank_end < head->vblank_start &&
        head->hblank_start < head->htotal && head->vblank_start < head->vtotal;
}
