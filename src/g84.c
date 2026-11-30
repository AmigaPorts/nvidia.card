/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2007,2010 NVIDIA Corporation
 * Copyright 2012, 2013, 2015 Red Hat Inc. (MIT, see COPYING.MIT)
 * ROM selection and VRAM size follow Nouveau shadowrom.c, shadowramin.c,
 * subdev/pci/base.c and ramnv50.c at fe6ff8d5d675c01793b9f051d16055dd4aa75244.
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

static bool readOutputTable(
    const struct NvidiaRegisters* registers, unsigned rom, unsigned limit, uint64_t vram, struct G84Firmware* firmware)
{
    unsigned signature = romWord(registers, rom, 2);

    if (signature != 0xaa55 && signature != 0x4e56 && signature != 0xbb77) {
        return false;
    }

    unsigned dcb = romWord(registers, rom + 0x36, 2);

    if (!dcb || dcb > limit - 10 || romByte(registers, rom + dcb) != 0x40 ||
        romWord(registers, rom + dcb + 6, 4) != 0x4edcbdcb) {
        return false;
    }

    unsigned header = romByte(registers, rom + dcb + 1);
    unsigned count = romByte(registers, rom + dcb + 2);
    unsigned stride = romByte(registers, rom + dcb + 3);
    unsigned buses = romWord(registers, rom + dcb + 4, 2);

    if (header < 10 || stride < 8 || dcb + header + count * stride > limit || !buses || buses > limit - 4) {
        return false;
    }
    unsigned bus_header = romByte(registers, rom + buses + 1);
    unsigned bus_count = romByte(registers, rom + buses + 2);
    unsigned bus_stride = romByte(registers, rom + buses + 3);

    if (bus_header < 4 || bus_stride < 4 || buses + bus_header + bus_count * bus_stride > limit) {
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

        if (type != 2 || (descriptor & 0x300000) || !heads || !mask || (mask & (mask - 1)) || bus >= bus_count) {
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

// Bit zero of the PCI mirror selects the shadow. Keep the caller's selector
// across both output discovery and diagnostic reads of the physical PROM.
static bool selectProm(
    const struct NvidiaRegisters* registers, void (*write32)(void*, uint32_t, uint32_t), uint32_t* selector)
{
    *selector = registers->read32(registers->context, 0x088050);

    if (*selector == UINT32_MAX) {
        return false;
    }
    if (!(*selector & 1)) {
        return true;
    }
    if (!write32) {
        return false;
    }

    write32(registers->context, 0x088050, *selector & ~1u);
    if (registers->read32(registers->context, 0x088050) == (*selector & ~1u)) {
        return true;
    }

    write32(registers->context, 0x088050, *selector);
    return false;
}

static bool restoreProm(
    const struct NvidiaRegisters* registers, void (*write32)(void*, uint32_t, uint32_t), uint32_t selector)
{
    if (selector & 1) {
        write32(registers->context, 0x088050, selector);
        return registers->read32(registers->context, 0x088050) == selector;
    }

    return true;
}

unsigned copyG84Prom(const struct NvidiaRegisters* registers, void (*write32)(void*, uint32_t, uint32_t),
    uint8_t* image, unsigned capacity)
{
    const unsigned rom = 0x300000;

    if (!registers || !registers->read32 || registers->size < rom + G84_PROM_SIZE || !image ||
        ((registers->read32(registers->context, 0) >> 20) & 0x1ff) != 0x84) {
        return 0;
    }

    uint32_t selector;
    if (!selectProm(registers, write32, &selector)) {
        return 0;
    }

    unsigned size = 0;
    if (romWord(registers, rom, 2) == 0xaa55) {
        unsigned legacy = romByte(registers, rom + 2) * 512;
        unsigned pci = romWord(registers, rom + 0x18, 2);

        // PCIR gives the full PCI image length. The legacy header describes
        // the portion used during option-ROM initialization and checksumming.
        if (pci >= 0x1a && pci + 0x18 <= legacy && romWord(registers, rom + pci, 4) == 0x52494350 &&
            romWord(registers, rom + pci + 4, 2) == 0x10de && romWord(registers, rom + pci + 0x0a, 2) >= 0x18 &&
            romByte(registers, rom + pci + 0x14) == 0) {
            unsigned bytes = romWord(registers, rom + pci + 0x10, 2) * 512;
            if (bytes >= legacy && bytes <= capacity && bytes <= G84_PROM_SIZE) {
                uint8_t sum = 0;
                for (unsigned i = 0; i < bytes; i += 4) {
                    uint32_t word = registers->read32(registers->context, rom + i);
                    for (unsigned j = 0; j < 4; ++j) {
                        image[i + j] = word >> (8 * j);
                        if (i < legacy) {
                            sum += image[i + j];
                        }
                    }
                }
                if (!sum) {
                    size = bytes;
                }
            }
        }
    }

    return restoreProm(registers, write32, selector) ? size : 0;
}

bool readG84Firmware(
    const struct NvidiaRegisters* registers, struct G84Firmware* firmware, void (*write32)(void*, uint32_t, uint32_t))
{
    if (!registers || !registers->read32 || registers->size < 0x800000 || !firmware) {
        return false;
    }

    uint32_t chip = registers->read32(registers->context, 0);
    if (((chip >> 20) & 0x1ff) != 0x84) {
        return false;
    }

    uint32_t amount = registers->read32(registers->context, 0x10020c);
    if (amount == UINT32_MAX) {
        return false;
    }

    uint64_t vram = (uint64_t)(amount & 0xff) << 32 | (amount & 0xffffff00);
    uint32_t shadow = registers->read32(registers->context, 0x619f04);
    if ((shadow & 11) == 9 && vram > 0x100000) {
        uint64_t window = (uint64_t)registers->read32(registers->context, 0x1700) << 16;
        uint64_t image = (uint64_t)(shadow >> 8) << 16;
        if (!image) {
            image = window + 0xf0000;
        }

        if (image >= window && image - window <= 0xf0000 && image + 0x10000 <= vram &&
            readOutputTable(registers, 0x700000 + (unsigned)(image - window), 0x10000, vram, firmware)) {
            firmware->shadow_offset = 0x700000 + (unsigned)(image - window);
            return true;
        }
    }

    uint32_t selector;
    if (!selectProm(registers, write32, &selector)) {
        return false;
    }

    struct G84Firmware result;
    bool valid = false;
    if (romWord(registers, 0x300000, 2) == 0xaa55) {
        unsigned bytes = romByte(registers, 0x300002) * 512;
        if (bytes) {
            valid = readOutputTable(registers, 0x300000, bytes < 0x10000 ? bytes : 0x10000, vram, &result);
        }
    }

    if (!restoreProm(registers, write32, selector)) {
        return false;
    }
    if (valid) {
        *firmware = result;
    }
    return valid;
}
