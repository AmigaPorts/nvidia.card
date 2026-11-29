/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2007,2010 NVIDIA Corporation
 * Copyright 2012 Red Hat Inc. (PRAMIN shadow validity, see COPYING.MIT)
 * G84 ROM window and DCB layout from xf86-video-nv 2.1.24. See COPYING.NVIDIA.
 */
#include "g84.h"

static unsigned romByte(const struct NvidiaRegisters* registers, unsigned offset)
{
    uint32_t word = registers->read32(registers->context, offset & ~3u);

    return (word >> ((offset & 3) * 8)) & 255;
}

static uint32_t romWord(const struct NvidiaRegisters* registers, unsigned offset, unsigned length)
{
    uint32_t value = 0;

    for (unsigned byte = 0; byte < length; ++byte) {
        value |= (uint32_t)romByte(registers, offset + byte) << (byte * 8);
    }
    return value;
}

bool readG84Firmware(const struct NvidiaRegisters* registers, struct G84Firmware* firmware)
{
    if (!registers || !registers->read32 || registers->size < 0x800000 || !firmware) {
        return false;
    }

    uint32_t chip = registers->read32(registers->context, 0);

    if (((chip >> 20) & 0x1ff) != 0x84) {
        return false;
    }

    uint32_t amount = registers->read32(registers->context, 0x10020c);
    uint64_t vram = (amount & ~UINT32_C(1023)) | ((uint64_t)(amount & 1) << 32);
    uint32_t shadow = registers->read32(registers->context, 0x619f04);
    if ((shadow & 11) != 9 || vram <= 0x100000) {
        return false;
    }

    // PRAMIN exposes a one-MiB window. Only read a shadow in the aperture
    // already selected by firmware, on a board with initialized video RAM.
    uint64_t window = (uint64_t)registers->read32(registers->context, 0x1700) << 16;
    uint64_t image = (uint64_t)(shadow >> 8) << 16;
    if (!image) {
        image = window + 0xf0000;
    }
    if (window >= vram || image < window || image - window > 0xf0000 || image + 0x10000 > vram) {
        return false;
    }

    unsigned rom = 0x700000 + (unsigned)(image - window);
    unsigned signature = romWord(registers, rom, 2);

    if (signature != 0xaa55 && signature != 0x4e56 && signature != 0xbb77) {
        return false;
    }

    unsigned dcb = romWord(registers, rom + 0x36, 2);

    if (!dcb || dcb > 0x10000 - 10 || romByte(registers, rom + dcb) != 0x40 ||
        romWord(registers, rom + dcb + 6, 4) != 0x4edcbdcb) {
        return false;
    }

    unsigned header = romByte(registers, rom + dcb + 1);
    unsigned count = romByte(registers, rom + dcb + 2);
    unsigned stride = romByte(registers, rom + dcb + 3);
    unsigned buses = romWord(registers, rom + dcb + 4, 2);

    if (header < 10 || stride < 8 || dcb + header + count * stride > 0x10000 ||
        !buses || buses > 0x10000 - 4) {
        return false;
    }
    unsigned bus_header = romByte(registers, rom + buses + 1);
    unsigned bus_count = romByte(registers, rom + buses + 2);
    unsigned bus_stride = romByte(registers, rom + buses + 3);

    if (bus_header < 4 || bus_stride < 4 || buses + bus_header + bus_count * bus_stride > 0x10000) {
        return false;
    }

    struct G84Firmware result = {.vram = vram};

    for (unsigned i = 0; i < count; ++i) {
        unsigned entry = rom + dcb + header + i * stride;
        uint32_t descriptor = romWord(registers, entry, 4);
        unsigned type = descriptor & 15;

        if (type == 14) {
            break;
        }
        unsigned mask = descriptor >> 24 & 15;
        unsigned bus = descriptor >> 4 & 15;
        unsigned heads = descriptor >> 8 & 3;

        if (type != 2 || (descriptor & 0x300000) || !heads || !mask ||
            (mask & (mask - 1)) || bus >= bus_count) {
            continue;
        }
        uint32_t wiring = romWord(registers, rom + buses + bus_header + bus * bus_stride, 4);
        unsigned link = (romByte(registers, entry + 4) >> 4) & 3;

        if ((wiring >> 24) != 5 || (wiring & 255) >= 10 || !link) {
            continue;
        }
        if (result.count == sizeof(result.outputs) / sizeof(result.outputs[0])) {
            return false;
        }
        result.outputs[result.count++] = (struct G84Output){__builtin_ctz(mask), heads, link, wiring & 255};
    }

    *firmware = result;
    return true;
}
