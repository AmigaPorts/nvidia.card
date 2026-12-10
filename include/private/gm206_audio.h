/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "display_mode.h"
#include "gm206.h"

#define GM206_ELD_BYTES 96

struct Gm206Audio {
    uint8_t eld[GM206_ELD_BYTES];
    unsigned eld_size;
    bool hdmi, audio;
    bool enabled, present;
};

// Parse a complete, checksummed EDID. No hardware accesses or allocations.
bool readGm206AudioEdid(const uint8_t* edid, unsigned bytes, struct Gm206Audio* audio);

// The caller owns the head and SOR. Publish presence only after the video
// modeset completes, and withdraw it before detaching or reprogramming the head.
bool enableGm206Audio(const struct Gm206HdmiIo* io, unsigned head, unsigned sor,
    const struct NvidiaMode* mode, struct Gm206Audio* audio);
bool disableGm206Audio(const struct Gm206HdmiIo* io, unsigned head, unsigned sor,
    struct Gm206Audio* audio);
