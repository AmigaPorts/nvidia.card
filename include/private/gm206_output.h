/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "display_mode.h"
#include "gm206_channel.h"
#include "post.h"
#include "gm206_audio.h"

#define GM206_LINEAR_LUT_BYTES (257u * 8u)

struct Gm206Output {
    struct Gm206Channel* ch;
    struct Gm206HdmiIo display;
    struct NvidiaPostIo firmware_io;
    const uint8_t* rom;
    unsigned rom_size, head;
    uint64_t lut_offset;
    uint32_t palette_offset;
    struct Gm206Hdmi port;
    struct Gm206Audio audio;
    struct Gm206PadBinding binding;
    bool cold_init;

    struct NvidiaMode mode;
    struct Gm206TmdsMode armed;
    struct Gm206Surface surface;
    struct Gm206Rect viewport;
    bool attached, visible, powered;
};

// The palette is 256 packed RGB triplets in Picasso96 index order.
bool setGm206Palette(struct Gm206Output* output, const uint8_t rgb[256 * 3]);
bool writeGm206LinearLut(volatile uint8_t* dst, unsigned bytes);
// Number of matching entries before the first differing RGB triplet, or -1 if unavailable.
int checkGm206LinearLut(const struct Gm206Output* output, uint16_t rgb[3]);
bool setGm206Output(struct Gm206Output* output, const struct NvidiaMode* mode,
    const struct Gm206Surface* surface, struct Gm206Rect viewport, bool visible);
bool displayGm206Output(struct Gm206Output* output, bool visible);
bool blankGm206Output(struct Gm206Output* output);
