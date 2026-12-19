/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/types.h>

enum { NV_STATUS_REVISION = 15, NV_STATUS_OFFSET = 174 };
enum { NV_DISPLAY_CHECK_REVISION = 24, NV_LUT_ENTRIES = 257 };
enum { NV_OFFLINE, NV_READY, NV_BUSY };
enum { NV_DVI, NV_TMDS, NV_DP };

// Copy values only. No driver-owned pointers may escape the query.
struct NvidiaStatus {
    ULONG board, vram_mib, p96_bytes;
    ULONG width, height, pixel_hz, output;
    ULONG queued, slots, submitted;
    ULONG temperature;
    BOOL active, audio, copy, fill, graphics, registry, queue_error;
    // Appended in 1.16. Older callers pass the size of the original prefix.
    ULONG core_khz, memory_khz;
};

// Only an explicit diagnostic requests PCI reads of the display LUT.
struct NvidiaDisplayCheck {
    struct NvidiaStatus status;
    LONG lut_matches;
    UWORD lut_rgb[3];
};
