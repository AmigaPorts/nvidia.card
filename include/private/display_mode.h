/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gm206_2d.h"

#define GM206_MODE_COMMAND_BYTES 100
#define GM206_SURFACE_COMMAND_BYTES 36
#define GM206_DISPLAY_INSTANCE_BYTES (4096 + 24)
#define GM206_SCANOUT_HANDLE 1
#define GM206_UPDATE_COMMAND_BYTES 28
#define GM206_SOR_COMMAND_BYTES 8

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

// Configure the bitmap and visible rectangle on the core display channel.
// dma_handle names the bound VRAM object. Activation is a separate UPDATE.
bool encodeGm206Scanout(unsigned head, uint32_t dma_handle, const struct Gm206Surface* surface,
    struct Gm206Rect viewport, void* buffer, size_t size);

// Build the initial core-channel handle table and its linear VRAM descriptor.
// The caller owns the instance block and the page-aligned VRAM extent.
bool encodeGm206DisplayInstance(uint64_t vram_start, uint64_t vram_bytes, void* buffer, size_t size);

// Assign the owned transmitter to a head for single-link TMDS, or detach
// it when disabled. This takes effect with the rest of the mode at UPDATE.
bool encodeGm206TmdsOutput(unsigned sor, unsigned head, unsigned tx_link, bool enabled, void* buffer, size_t size);

// Complete an independent core-channel update. Clear the completion word at
// offset in the DMA object before submitting, then wait for the GPU to set it.
bool encodeGm206Update(uint32_t dma_handle, unsigned offset, void* buffer, size_t size);
