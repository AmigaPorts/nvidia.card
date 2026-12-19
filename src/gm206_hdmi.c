/* SPDX-License-Identifier: MIT */
/* Copyright 2012, 2014, 2015 Red Hat Inc. See COPYING.MIT.
 * PMGR I2C bus/pad registers and ROM selection follow Nouveau busgf119.c,
 * padgm200.c, shadowrom.c and shadowramin.c at fe6ff8d5d675. Board routing
 * follows NVIDIA's Device Control Block 4.x Specification. */
#include "gm206.h"
#include "gm206_rom.h"

static unsigned word(const uint8_t* p)
{
    return p[0] | p[1] << 8;
}

static uint32_t dword(const uint8_t* p)
{
    return word(p) | (uint32_t)word(p + 2) << 16;
}

static uint32_t readReg(const struct Gm206HdmiIo* io, unsigned offset)
{
    return io->registers.read32(io->registers.context, offset);
}

static void writeReg(const struct Gm206HdmiIo* io, unsigned offset, uint32_t value)
{
    io->write32(io->registers.context, offset, value);
}

static bool isGm206(const struct Gm206HdmiIo* io)
{
    return io && io->registers.read32 && io->write32 && io->registers.size >= 4 &&
        ((readReg(io, 0) >> 20) & 0x1ff) == 0x126;
}

static unsigned copyLegacy(const struct Gm206HdmiIo* io, unsigned address, uint8_t* image, unsigned capacity)
{
    uint32_t header = readReg(io, address);
    unsigned size = ((header >> 16) & 255) * 512;
    if ((header & 65535) != 0xaa55 || !size || size > capacity || size > io->registers.size - address) {
        return 0;
    }

    uint8_t sum = 0;
    for (unsigned i = 0; i < size; i += 4) {
        uint32_t data = readReg(io, address + i);
        for (unsigned j = 0; j < 4; ++j) {
            image[i + j] = data >> (8 * j);
            sum += image[i + j];
        }
    }
    unsigned pci = word(image + 0x18);
    if (sum || pci < 0x1a || pci > size - 0x18 || dword(image + pci) != 0x52494350 ||
        word(image + pci + 4) != 0x10de || image[pci + 0x14] != 0) {
        return 0;
    }
    return size;
}

// Copy images in physical order. The NVIDIA extension can follow an EFI image
// whose standard PCI header already marks it as the last image.
static unsigned copyChain(const struct Gm206HdmiIo* io, unsigned address, uint8_t* image, unsigned capacity)
{
    if (capacity > GM206_PROM_SIZE) {
        capacity = GM206_PROM_SIZE;
    }
    if (capacity > io->registers.size - address) {
        capacity = io->registers.size - address;
    }

    unsigned copied = copyLegacy(io, address, image, capacity);
    if (!copied) {
        return 0;
    }
    unsigned base = 0;
    for (;;) {
        struct Gm206RomPart part;
        enum Gm206RomStatus status = inspectGm206RomPart(image + base, copied - base, &part);
        if (status == GM206_ROM_INVALID) {
            return 0;
        }

        unsigned next;
        if (status == GM206_ROM_INCOMPLETE) {
            if (capacity - copied < 512) {
                return 0;
            }
            next = copied + 512;
        } else {
            if (part.size > capacity - base || part.size < copied - base) {
                return 0;
            }
            next = base + part.size;
        }
        for (; copied < next; copied += 4) {
            uint32_t data = readReg(io, address + copied);
            for (unsigned j = 0; j < 4; ++j) {
                image[copied + j] = data >> (8 * j);
            }
        }
        if (status == GM206_ROM_OK) {
            if (part.last) {
                return copied;
            }
            base = copied;
        }
    }
}

static unsigned copyRom(const struct Gm206HdmiIo* io, uint8_t* image, unsigned capacity, bool full)
{
    if (!image || !capacity || !isGm206(io) || io->registers.size < 0x700004) {
        return 0;
    }

    unsigned size = 0;
    uint32_t selector = readReg(io, 0x088050);
    if (selector != UINT32_MAX) {
        if (selector & 1) {
            writeReg(io, 0x088050, selector & ~1u);
        }
        if (readReg(io, 0x088050) == (selector & ~1u)) {
            size = full ? copyChain(io, 0x300000, image, capacity) : copyLegacy(io, 0x300000, image, capacity);
        }
        if (selector & 1) {
            writeReg(io, 0x088050, selector);
            if (readReg(io, 0x088050) != selector) {
                return 0;
            }
        }
    }
    if (size) {
        return size;
    }

    uint32_t shadow = readReg(io, 0x619f04);
    if ((readReg(io, 0x021c04) & 1) || (shadow & 11) != 9) {
        return 0;
    }
    uint32_t window = readReg(io, 0x1700);
    if (window == UINT32_MAX) {
        return 0;
    }
    uint32_t target = shadow >> 8;
    if (!target) {
        if (window > UINT32_MAX - 15) {
            return 0;
        }
        target = window + 15;
    }
    if (target != window) {
        writeReg(io, 0x1700, target);
    }
    if (readReg(io, 0x1700) == target) {
        size = full ? copyChain(io, 0x700000, image, capacity) : copyLegacy(io, 0x700000, image, capacity);
    }
    if (target != window) {
        writeReg(io, 0x1700, window);
        if (readReg(io, 0x1700) != window) {
            return 0;
        }
    }
    return size;
}

unsigned copyGm206LegacyRom(const struct Gm206HdmiIo* io, uint8_t* image, unsigned capacity)
{
    return copyRom(io, image, capacity, false);
}

unsigned copyGm206FirmwareRom(const struct Gm206HdmiIo* io, uint8_t* image, unsigned capacity)
{
    return copyRom(io, image, capacity, true);
}

static const uint8_t* table(const uint8_t* image, unsigned size, unsigned offset, unsigned version,
    unsigned header, unsigned stride)
{
    if (!offset || offset > size || size - offset < 4) {
        return 0;
    }
    const uint8_t* t = image + offset;
    if (t[0] != version || t[1] < header || t[3] < stride || (unsigned)t[1] + t[2] * t[3] > size - offset) {
        return 0;
    }
    return t;
}

// GPIO tags from NVIDIA DCB 4.1. Observe changes on the board's assigned
// lines without assuming a pin number or polarity for any connector.
unsigned gm206HotplugLines(const uint8_t* image, unsigned size)
{
    if (!image || size < 0x38 || word(image) != 0xaa55) {
        return 0;
    }
    const uint8_t* dcb = table(image, size, word(image + 0x36), 0x41, 0x16, 8);
    if (!dcb || dword(dcb + 6) != 0x4edcbdcb) {
        return 0;
    }
    const uint8_t* gpio = table(image, size, word(dcb + 10), 0x41, 4, 5);
    if (!gpio) {
        return 0;
    }

    unsigned mask = 0;
    for (unsigned i = 0; i < gpio[2]; ++i) {
        const uint8_t* pin = gpio + gpio[1] + i * gpio[3];
        unsigned tag = pin[1];
        if (tag == 7 || tag == 8 || tag == 81 || tag == 82 || (tag >= 94 && tag <= 96)) {
            mask |= 1u << (pin[0] & 31);
        }
    }
    return mask;
}

bool gm206DviConnector(unsigned type)
{
    return type == 0x30 || type == 0x31 || type == 0x38 || type == 0x39 ||
        (type >= 0x52 && type <= 0x55);
}

bool findGm206Port(const uint8_t* image, unsigned size, unsigned index, struct Gm206Hdmi* output)
{
    if (!image || !output || size < 0x38 || word(image) != 0xaa55) {
        return false;
    }
    const uint8_t* dcb = table(image, size, word(image + 0x36), 0x41, 0x16, 8);
    if (!dcb || dword(dcb + 6) != 0x4edcbdcb) {
        return false;
    }
    const uint8_t* ccb = table(image, size, word(dcb + 4), 0x41, 4, 4);
    const uint8_t* connectors = table(image, size, word(dcb + 0x14), 0x40, 4, 4);
    if (!ccb || !connectors) {
        return false;
    }
    for (unsigned i = 0; i < dcb[2]; ++i) {
        const uint8_t* entry = dcb + dcb[1] + i * dcb[3];
        uint32_t path = dword(entry);
        if ((path & 15) == 14) {
            break;
        }
        // The DCB identifies the physical connector and its communication channel.
        unsigned bus = (path >> 4) & 15;
        unsigned conn = (path >> 12) & 15;
        bool dp = (path & 15) == 6;
        if ((path & 0x00300000) || (!dp && (path & 15) != 2) ||
            bus == 15 || bus >= ccb[2] || conn >= connectors[2]) {
            continue;
        }
        unsigned type = connectors[connectors[1] + conn * connectors[3]];
        bool external_dp = type == 0x46 || type == 0x48 || (type >= 0x56 && type <= 0x59) ||
            type == 0x64 || type == 0x65;
        bool dvi = gm206DviConnector(type);
        if ((!external_dp && (dp || (!dvi && type != 0x61 && type != 0x63))) || (entry[4] & 3)) {
            continue;
        }
        // GM20x encodes output pads in the resource mask. The SOR is routed separately.
        unsigned wiring = word(ccb + ccb[1] + bus * ccb[3]);
        struct Gm206Hdmi route = {.connector = conn, .heads = (path >> 8) & 15,
            .pads = (path >> 24) & 15, .links = (entry[4] >> 4) & 3,
            .drive = wiring & 31, .aux = (wiring >> 5) & 31, .type = type, .native_dp = dp};
        if (dp) {
            unsigned rate = entry[6] >> 5;
            route.rate = rate == 0 ? 6 : rate == 1 ? 10 : rate == 2 ? 20 : 0;
            route.lanes = entry[7] & 15;
            if (route.lanes == 3 || route.lanes == 15) {
                route.lanes = route.lanes == 3 ? 2 : 4;
            }
            if (route.aux >= 8 || !route.rate || (route.lanes != 1 && route.lanes != 2 && route.lanes != 4)) {
                continue;
            }
        } else if (route.drive == 31 || (dword(entry + 4) & (1u << 20))) {
            continue;
        }
        if (!route.heads || !route.pads || !route.links || (route.aux != GM206_NO_AUX && route.aux >= 8)) {
            continue;
        }
        if (index == 0) {
            *output = route;
            return true;
        }
        --index;
    }
    return false;
}

bool findGm206Hdmi(const uint8_t* image, unsigned size, unsigned index, struct Gm206Hdmi* output)
{
    struct Gm206Hdmi port;
    for (unsigned i = 0; output && findGm206Port(image, size, i, &port); ++i) {
        if (port.type == 0x61 || port.type == 0x63) {
            if (!index) {
                *output = port;
                return true;
            }
            --index;
        }
    }
    return false;
}

enum DdcPins {
    RELEASE_SCL = 1,
    RELEASE_SDA = 2,
    ENABLE_BUS = 4,
    SENSE_SCL = 0x10,
    SENSE_SDA = 0x20
};

struct DdcBus {
    const struct Gm206HdmiIo* io;
    unsigned reg;
    uint32_t control;
};

static bool setLines(struct DdcBus* bus, unsigned level)
{
    const struct Gm206HdmiIo* io = bus->io;
    writeReg(io, bus->reg, bus->control | level);
    io->delay(io->timer, 5);
    if (!(level & RELEASE_SCL)) {
        return true;
    }

    // The monitor may stretch SCL for up to 10 ms after the master releases it.
    for (unsigned i = 0; i < 2000; ++i) {
        uint32_t pins = readReg(io, bus->reg);
        if (pins == UINT32_MAX) {
            return false;
        }
        if (pins & SENSE_SCL) {
            return true;
        }
        io->delay(io->timer, 5);
    }
    return false;
}

static bool start(struct DdcBus* bus)
{
    return setLines(bus, RELEASE_SDA) && setLines(bus, RELEASE_SDA | RELEASE_SCL) &&
        (readReg(bus->io, bus->reg) & SENSE_SDA) && setLines(bus, RELEASE_SCL) && setLines(bus, 0);
}

static int transfer(struct DdcBus* bus, unsigned value, bool receive, bool last)
{
    unsigned data = 0;
    for (unsigned i = 0; i < 9; ++i) {
        bool release = i == 8 ? !receive || last : receive || (value & 128);
        unsigned sda = release ? RELEASE_SDA : 0;
        if (!setLines(bus, sda) || !setLines(bus, sda | RELEASE_SCL)) {
            return -1;
        }
        unsigned bit = (readReg(bus->io, bus->reg) & SENSE_SDA) != 0;
        setLines(bus, sda);
        if (i < 8) {
            data = (data << 1) | bit;
            value <<= 1;
        } else if (!receive && bit) {
            return -1;
        }
    }
    return data;
}

bool readGm206HdmiEdid(const struct Gm206HdmiIo* io, const struct Gm206Hdmi* output, unsigned block, uint8_t* data)
{
    if (!data || !output || !isGm206(io) || !io->delay || block > 255 || output->drive >= 31 ||
        (output->aux != GM206_NO_AUX && output->aux >= 8) || io->registers.size < 0xd980 + 7 * 0x50) {
        return false;
    }

    unsigned reg = 0x00d014 + output->drive * 0x20;
    uint32_t original = readReg(io, reg);
    if (original == UINT32_MAX) {
        return false;
    }
    unsigned pad = 0x00d970 + output->aux * 0x50;
    uint32_t mode = 0, power = 0;
    if (output->aux != GM206_NO_AUX) {
        mode = readReg(io, pad);
        power = readReg(io, pad + 12);
        if (mode == UINT32_MAX || power == UINT32_MAX) {
            return false;
        }
        writeReg(io, pad, (mode & ~0xc003u) | 0xc001);
        writeReg(io, pad + 12, power & ~1u);
    }

    struct DdcBus bus = {io, reg, (original & ~7u) | ENABLE_BUS};
    bool idle = setLines(&bus, RELEASE_SDA | RELEASE_SCL) && (readReg(io, reg) & SENSE_SDA);
    bool ok = idle && start(&bus);
    // The first two blocks use the legacy EDID address; later blocks select an E-DDC segment.
    if (ok && block >= 2) {
        ok = transfer(&bus, 0x60, false, false) >= 0 && transfer(&bus, block / 2, false, false) >= 0 && start(&bus);
    }
    ok = ok && transfer(&bus, 0xa0, false, false) >= 0 && transfer(&bus, (block & 1) * 128, false, false) >= 0 &&
        start(&bus) && transfer(&bus, 0xa1, false, false) >= 0;

    uint8_t bytes[128], sum = 0;
    for (unsigned i = 0; ok && i < sizeof(bytes); ++i) {
        int value = transfer(&bus, 255, true, i == 127);
        ok = value >= 0;
        bytes[i] = value;
        sum += bytes[i];
    }
    if (idle) {
        setLines(&bus, 0);
        bool stopped = setLines(&bus, RELEASE_SCL) && setLines(&bus, RELEASE_SCL | RELEASE_SDA);
        ok = ok && stopped;
    }
    writeReg(io, reg, original);
    if (output->aux != GM206_NO_AUX) {
        writeReg(io, pad, mode);
        writeReg(io, pad + 12, power);
    }

    if (!ok || sum) {
        return false;
    }
    if (!block) {
        if (bytes[0] || bytes[7] || !(bytes[20] & 0x80) || bytes[18] != 1) {
            return false;
        }
        for (unsigned i = 1; i < 7; ++i) {
            if (bytes[i] != 0xff) {
                return false;
            }
        }
    }
    for (unsigned i = 0; i < sizeof(bytes); ++i) {
        data[i] = bytes[i];
    }
    return true;
}
