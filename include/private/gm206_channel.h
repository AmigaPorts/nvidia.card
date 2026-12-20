/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stddef.h>
#include "gm206.h"
#include "gm206_vram.h"

struct NvidiaPostIo;
struct Gm206TmdsMode;

bool readGm206Wpr(const struct Gm206HdmiIo* io, uint64_t* first, uint64_t* end);
bool findGm206VramRange(const struct Gm206HdmiIo* io, struct Gm206VramRange owned,
    uint32_t aperture_bytes, struct Gm206VramRange* range);

struct Gm206Channel {
    struct Gm206HdmiIo io;
    struct NvidiaRegisters bar1;
    void (*write_vram)(void*, uint32_t, uint32_t);
    uint32_t instance, push, dma_base, pixels, pixel_bytes;
    uint32_t saved_push, saved_limit, saved_fetch, put;
    bool owned, failed;
};

// Reserve the notifier and LUTs before the first displayable pixel.
#define GM206_HEAD_BYTES 8192u

// The exclusive PCI owner supplies idle display hardware and a normal VRAM
// region free of all its other live allocations. BAR1 must map VRAM from 0.
// pixels is the physical BAR1 offset for P96. Scanout addresses are relative
// to dma_base. instance_image is temporary (GM206_DISPLAY_INSTANCE_BYTES).
bool openGm206Channel(struct Gm206Channel* channel, const struct Gm206HdmiIo* io,
    const struct NvidiaRegisters* bar1, void (*write_vram)(void*, uint32_t, uint32_t),
    struct Gm206VramRange owned, uint8_t* instance_image, size_t image_size);

// Submit an encoded little-endian method stream, append UPDATE, run the
// display supervisor and wait for both the notifier and DMA fetch completion.
// Caller serializes access and passes the TMDS modes for this transition.
bool submitGm206Channel(struct Gm206Channel* channel, const void* methods, unsigned bytes,
    const struct NvidiaPostIo* firmware_io, const uint8_t* rom, unsigned rom_size, unsigned head,
    const struct Gm206TmdsMode* armed, const struct Gm206TmdsMode* pending);

// Detach any scanout before closing. On a stop timeout owned stays true:
// keep all mappings and VRAM reservations until a later successful stop.
bool closeGm206Channel(struct Gm206Channel* channel);
