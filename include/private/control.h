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

enum {
    NV_LINK_UNKNOWN, NV_LINK_OWNER, NV_LINK_TOPOLOGY, NV_LINK_GPU, NV_LINK_BRIDGE,
    NV_LINK_DISAGREE, NV_LINK_LIMIT, NV_LINK_SPEEDS, NV_LINK_AUDIO_OWNED,
    NV_LINK_AUDIO_BUSY, NV_LINK_REFUSED, NV_LINK_RESTORED, NV_LINK_TRAINED
};

// Acquisition only. Do not retry link training while DMA is active.
struct NvidiaLinkCheck {
    UBYTE initial, common, limit, selected;
    UBYTE attempted, errors, reason;
};

// Read before the engine reset clears the failed channel's registers.
struct NvidiaQueueFault {
    ULONG fifo, graphics, trap, status;
    ULONG units, addressLow, addressHigh, info;
    // Appended in 1.32. The graphics reset loses the failing method.
    ULONG dataError, method, data, dataHigh;
};

// Cumulative P96 callback counts. A submission does not imply completion.
struct NvidiaBlitCounts {
    ULONG copies, copyDefaults, externalSources;
    ULONG fills, fillDefaults;
    ULONG waits, pending;
};

// Only an explicit diagnostic requests PCI reads of the display LUT.
struct NvidiaDisplayCheck {
    struct NvidiaStatus status;
    LONG lut_matches;
    UWORD lut_rgb[3];
    // Appended in 1.25. Keep the 1.24 display check prefix intact.
    struct NvidiaLinkCheck link;
    // Appended in 1.27. Zero means no reliable clock reading.
    ULONG initial_core_khz, initial_memory_khz, rated_core_khz;
    struct NvidiaQueueFault fault;
    // Appended in 1.35. Includes both BlitRect and BlitRectNoMaskComplete.
    struct NvidiaBlitCounts blits;
    // Appended in 1.36. Firmware values, separate from the live clock sample.
    ULONG boost_core_khz, rated_memory_khz;
    ULONG requested_uv; // GPIO regulator request, not a sensor measurement.
    ULONG speedo, rated_curve_uv, boost_curve_uv;
    ULONG state_curve_uv, temperature_fixed;
    ULONG rated_floor_uv; // Diagnostic only. Zero if unknown, ~0 if no VID fits.
    ULONG boost_floor_uv, voltage_ceiling_uv;
    ULONG rated_pll_khz, reference_khz; // Computed candidate and its validated input.
    UBYTE pll_m, pll_n, pll_p;
    BYTE pll_sdm;
};
