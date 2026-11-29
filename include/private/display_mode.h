/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GM206_MODE_COMMAND_BYTES 100

struct NvidiaMode {
    uint32_t width;
    uint32_t height;
    uint32_t htotal;
    uint32_t vtotal;
    uint32_t hsync_start;
    uint32_t vsync_start;
    uint32_t hsync_end;
    uint32_t vsync_end;
    uint32_t pixel_clock_hz;
    uint8_t output_depth;
    bool negative_hsync;
    bool negative_vsync;
};

// Encode progressive, unscaled head timing/view/output methods for the GM206
// core display channel. Clock must already be resolved by the connector/PLL
// backend. Buffer bytes have GPU little-endian order on every host.
// No hardware access, channel submission, UPDATE or connector routing occurs.
// The caller must reserve the complete command and synchronize its submission
// with memory, output and notification setup. Failure leaves buffer untouched.
bool encodeGm206Mode(unsigned head, const struct NvidiaMode* mode, void* buffer, size_t size);
