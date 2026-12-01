/* SPDX-License-Identifier: MIT */
/* Copyright 2012 Red Hat Inc. See COPYING.MIT.
 * VGA aperture follows Nouveau disp/vga.c at fe6ff8d5d675c017. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

// From NV50 onward each GPU exposes its own legacy CRTC ports through BAR0.
#define NVIDIA_VGA_CRTC_INDEX 0x6013d4
#define NVIDIA_VGA_CRTC_DATA  0x6013d5

static inline bool readNvidiaBootCrtc(void* context, uint8_t (*read8)(void*, uint32_t),
    void (*write8)(void*, uint32_t, uint8_t), uint8_t* cr00, uint8_t* cr1a)
{
    if (!read8 || !write8 || !cr00 || !cr1a) {
        return false;
    }

    // A disabled VGA aperture can return zero for every index and data read.
    uint8_t saved = read8(context, NVIDIA_VGA_CRTC_INDEX);
    write8(context, NVIDIA_VGA_CRTC_INDEX, 0);
    uint8_t horizontal = read8(context, NVIDIA_VGA_CRTC_DATA);
    bool selected = read8(context, NVIDIA_VGA_CRTC_INDEX) == 0;
    write8(context, NVIDIA_VGA_CRTC_INDEX, 0x1a);
    uint8_t repaint = read8(context, NVIDIA_VGA_CRTC_DATA);
    selected = selected && read8(context, NVIDIA_VGA_CRTC_INDEX) == 0x1a;
    write8(context, NVIDIA_VGA_CRTC_INDEX, saved);
    if (read8(context, NVIDIA_VGA_CRTC_INDEX) != saved || !selected) {
        return false;
    }

    *cr00 = horizontal;
    *cr1a = repaint;
    return true;
}
