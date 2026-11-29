/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdbool.h>
#include "registers.h"

#define NVIDIA_MAX_HEADS 4

struct NvidiaHead {
    uint32_t output;
    uint32_t control;
    uint32_t pixel_clock_hz;
    uint16_t htotal;
    uint16_t vtotal;
    uint16_t hsync_end;
    uint16_t vsync_end;
    uint16_t hblank_end;
    uint16_t vblank_end;
    uint16_t hblank_start;
    uint16_t vblank_start;
    uint16_t hline;
    uint16_t vline;
};

struct NvidiaDisplay {
    uint32_t boot0;
    uint32_t head_count;
    uint32_t head_mask;
    struct NvidiaHead heads[NVIDIA_MAX_HEADS];
};

enum NvidiaDisplayResult {
    NVIDIA_DISPLAY_OK,
    NVIDIA_DISPLAY_BAD_MAPPING,
    NVIDIA_DISPLAY_UNSUPPORTED_CHIP,
    NVIDIA_DISPLAY_BAD_HEADS
};

// Reads GM206's armed display state; does not acknowledge interrupts, change
// endian mode, reset the GPU, or write display/VRAM registers. Head availability
// is not a connected-monitor mask. The output is committed only on success.
enum NvidiaDisplayResult readGm206Display(const struct NvidiaRegisters* registers,
    struct NvidiaDisplay* display);

// Checks the raw sync-origin timing intervals. This does not establish that an
// output is connected, enabled, or progressive; connector/control state must
// also be checked before turning these intervals into a P96 display mode.
bool validNvidiaTiming(const struct NvidiaHead* head);
