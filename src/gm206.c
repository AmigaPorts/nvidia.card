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
 */
#include "gm206.h"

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
    result.head_mask = readRegister(registers, 0x612004) & 15;
    if (!result.head_count || result.head_count > NVIDIA_MAX_HEADS || (result.head_mask >> result.head_count)) {
        return NVIDIA_DISPLAY_BAD_HEADS;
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
