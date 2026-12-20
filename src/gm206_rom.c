/* SPDX-License-Identifier: MIT */
/* Copyright 2012, 2014, 2015 Red Hat Inc. See COPYING.MIT.
 * NVIDIA option-ROM image layout follows Nouveau bios/image.c, pcir.c and npde.c. */
#include "gm206_rom.h"

static unsigned word(const uint8_t* p)
{
    return p[0] | p[1] << 8;
}

static uint32_t dword(const uint8_t* p)
{
    return word(p) | (uint32_t)word(p + 2) << 16;
}

enum Gm206RomStatus inspectGm206RomPart(const uint8_t* part, unsigned available, struct Gm206RomPart* out)
{
    if (!part || !out) {
        return GM206_ROM_INVALID;
    }
    if (available < 0x1a) {
        return GM206_ROM_INCOMPLETE;
    }

    unsigned signature = word(part);
    unsigned pci = word(part + 0x18);
    if ((signature != 0xaa55 && signature != 0xbb77 && signature != 0x4e56) || pci < 0x1a) {
        return GM206_ROM_INVALID;
    }
    if (available < pci + 0x16) {
        return GM206_ROM_INCOMPLETE;
    }

    uint32_t record = dword(part + pci);
    unsigned length = word(part + pci + 10);
    if ((record != 0x52494350 && record != 0x5344504e && record != 0x53494752) || length < 0x16) {
        return GM206_ROM_INVALID;
    }

    struct Gm206RomPart info = {
        .size = word(part + pci + 0x10) * 512u,
        .type = part[pci + 0x14],
        .last = (part[pci + 0x15] & 0x80) != 0
    };
    unsigned ext = (pci + length + 15) & ~15u;
    if (pci + length > info.size) {
        return GM206_ROM_INVALID;
    }
    if (info.type == 0x70) {
        info.last = true;
    } else if (ext + 12 <= info.size) {
        if (ext + 12 > available) {
            return GM206_ROM_INCOMPLETE;
        }
        if (dword(part + ext) == 0x4544504e) {
            info.size = word(part + ext + 8) * 512u;
            info.last = (part[ext + 10] & 0x80) != 0;
            if (info.size < ext + 12) {
                return GM206_ROM_INVALID;
            }
        }
    }
    *out = info;
    return GM206_ROM_OK;
}

const uint8_t* gm206RomTable(const uint8_t* image, unsigned size, unsigned offset, unsigned version,
    unsigned header, unsigned stride)
{
    if (!image || !offset || offset > size || size - offset < 4) {
        return 0;
    }
    const uint8_t* t = image + offset;
    if (t[0] != version || t[1] < header || t[3] < stride || (unsigned)t[1] + t[2] * t[3] > size - offset) {
        return 0;
    }
    return t;
}

const uint8_t* gm206Dcb(const uint8_t* image, unsigned size)
{
    if (!image || size < 0x38 || word(image) != 0xaa55) {
        return 0;
    }
    const uint8_t* dcb = gm206RomTable(image, size, word(image + 0x36), 0x41, 0x16, 8);
    return dcb && dword(dcb + 6) == 0x4edcbdcb ? dcb : 0;
}

const uint8_t* gm206GpioTable(const uint8_t* image, unsigned size)
{
    const uint8_t* dcb = gm206Dcb(image, size);
    return dcb ? gm206RomTable(image, size, word(dcb + 10), 0x41, 4, 5) : 0;
}
