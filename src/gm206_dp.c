/* SPDX-License-Identifier: MIT */
/* Copyright 2012, 2014, 2015 Red Hat Inc. See COPYING.MIT.
 * Maxwell AUX, SST link training, drive parameters and stream watermark follow
 * Nouveau nvkm subdev/i2c/{auxgm200,padgm200,gm200}, subdev/bios/dp and
 * engine/disp/{dp,g94,gf119,gm107,gm200,nv50} at fe6ff8d5d675c01793b9f051d16055dd4aa75244. */
#include "gm206_dp.h"
#include <stddef.h>

static uint32_t readReg(const struct Gm206HdmiIo* io, unsigned offset)
{
    return io->registers.read32(io->registers.context, offset);
}

static void writeReg(const struct Gm206HdmiIo* io, unsigned offset, uint32_t value)
{
    io->write32(io->registers.context, offset, value);
}

static bool change(const struct Gm206HdmiIo* io, unsigned reg, uint32_t mask, uint32_t bits)
{
    uint32_t old = readReg(io, reg);
    if (old == UINT32_MAX) {
        return false;
    }

    writeReg(io, reg, (old & ~mask) | bits);
    return true;
}

static bool waitBits(const struct Gm206HdmiIo* io, unsigned reg, unsigned mask, unsigned value, unsigned count)
{
    while (count--) {
        uint32_t current = readReg(io, reg);
        if (current == UINT32_MAX) {
            return false;
        }
        if ((current & mask) == value) {
            return true;
        }
        io->delay(io->timer, 10);
    }
    return false;
}

static bool transaction(const struct Gm206HdmiIo* io, unsigned base, unsigned command, unsigned address,
    uint8_t* data, unsigned bytes)
{
    unsigned control = base + 0x24;
    uint32_t presence = readReg(io, base + 0x28);
    if (presence == UINT32_MAX || !(presence & 0x10000000)) {
        return false;
    }

    if (!(command & 1)) {
        for (unsigned i = 0; i < 16; i += 4) {
            uint32_t word = 0;
            for (unsigned j = 0; j < 4 && i + j < bytes; ++j) {
                word |= (uint32_t)data[i + j] << (8 * j);
            }
            writeReg(io, base + i, word);
        }
    }

    uint32_t request = (readReg(io, control) & ~0x8001f1ffu) | command << 12 | (bytes ? bytes - 1 : 0x100);
    writeReg(io, base + 0x20, address);
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        writeReg(io, control, request | 0x80000000);
        writeReg(io, control, request);
        if (attempt) {
            io->delay(io->timer, 400);
        }
        writeReg(io, control, request | 0x10000);
        if (!waitBits(io, control, 0x10000, 0, 200)) {
            return false;
        }
        uint32_t status = readReg(io, base + 0x28);
        unsigned reply = (status >> 16) & 15;
        if (status & 0xf00) {
            return false;
        }
        if (reply == 2 || reply == 8) {
            continue;
        }
        if (reply || ((command & 1) && (status & 31) != bytes)) {
            return false;
        }
        if (command & 1) {
            for (unsigned i = 0; i < bytes; i += 4) {
                uint32_t value = readReg(io, base + 0x10 + i);
                for (unsigned j = 0; j < 4 && i + j < bytes; ++j) {
                    data[i + j] = value >> (8 * j);
                }
            }
        }
        return true;
    }
    return false;
}

bool gm206Aux(const struct Gm206HdmiIo* io, unsigned aux, unsigned command, unsigned address,
    uint8_t* data, unsigned bytes)
{
    if (!io || !io->registers.read32 || !io->write32 || !io->delay || aux >= 8 ||
        command > 9 || address > 0xfffff || bytes > 16 || (bytes && !data)) {
        return false;
    }
    unsigned base = 0xd930 + 0x50 * aux;
    unsigned control = base + 0x24;
    if (io->registers.size < base + 0x50 || !waitBits(io, control, 0x07710000, 0, 100)) {
        return false;
    }

    uint32_t mode = readReg(io, base + 0x40);
    uint32_t power = readReg(io, base + 0x4c);
    uint32_t automatic = readReg(io, base + 0x38);
    if (mode == UINT32_MAX || power == UINT32_MAX || automatic == UINT32_MAX ||
        !change(io, control, 0x00700000, 0x00100000)) {
        return false;
    }

    bool ok = waitBits(io, control, 0x07000000, 0x01000000, 100);
    if (ok) {
        writeReg(io, base + 0x40, (mode & ~0xc003u) | 2);
        writeReg(io, base + 0x4c, power & ~1u);
        writeReg(io, base + 0x38, automatic & ~0x10000u);
        ok = transaction(io, base, command, address, data, bytes);
        writeReg(io, base + 0x38, automatic);
        writeReg(io, base + 0x4c, power);
        writeReg(io, base + 0x40, mode);
    }
    return change(io, control, 0x00710000, 0) && ok;
}

bool readGm206DpEdid(const struct Gm206HdmiIo* io, const struct Gm206Hdmi* port, unsigned block, uint8_t* data)
{
    if (!port || !port->native_dp || block > 255 || !data) {
        return false;
    }
    uint8_t offset = (block & 1) * 128;
    uint8_t segment = block >> 1;
    unsigned aux = port->aux;
    bool ok = (!segment || gm206Aux(io, aux, 4, 0x30, &segment, 1)) &&
        gm206Aux(io, aux, 4, 0x50, &offset, 1);
    uint8_t buffer[128];
    for (unsigned i = 0; ok && i < 128; i += 16) {
        ok = gm206Aux(io, aux, i == 112 ? 1 : 5, 0x50, buffer + i, 16);
    }
    if (!ok) {
        gm206Aux(io, aux, 0, 0x50, NULL, 0);
        return false;
    }

    uint8_t sum = 0;
    for (unsigned i = 0; i < 128; ++i) {
        sum += buffer[i];
    }
    if (sum || (!block && (buffer[0] || buffer[7] || buffer[18] != 1 || !(buffer[20] & 128)))) {
        return false;
    }
    for (unsigned i = 1; !block && i < 7; ++i) {
        if (buffer[i] != 255) {
            return false;
        }
    }
    for (unsigned i = 0; i < 128; ++i) {
        data[i] = buffer[i];
    }
    return true;
}

static unsigned word(const uint8_t* p)
{
    return p[0] | p[1] << 8;
}

bool planGm206Dp(const uint8_t* image, unsigned size, unsigned table, const struct Gm206Hdmi* port,
    const uint8_t caps[16], unsigned hz, unsigned width, unsigned total, struct Gm206DpLink* link)
{
    if (!image || !port || !port->native_dp || !link || !caps || !table || table > size || size - table < 9 ||
        (port->lanes != 1 && port->lanes != 2 && port->lanes != 4) || hz < 25000000 || width < 26 ||
        total < width || total - width < 8 || total > 65535 ||
        caps[0] < 0x10 || caps[0] > 0x14 || port->aux >= 8 || (caps[14] & 127) > 4) {
        return false;
    }

    const uint8_t* dir = image + table;
    unsigned data = dir[1] + dir[2] * dir[3];
    if ((dir[0] != 0x40 && dir[0] != 0x41) || dir[1] < 8 || dir[2] < 2 || dir[4] < 17 ||
        dir[6] != 4 || data + dir[5] * dir[6] * dir[7] > size - table) {
        return false;
    }

    const uint8_t* out = NULL;
    unsigned wiring = port->pads | (port->links << 6);
    for (unsigned i = 0; i < dir[3]; ++i) {
        unsigned offset = word(dir + dir[1] + i * dir[2]);
        if (offset && offset <= size && size - offset >= dir[4] && word(image + offset) == 6 &&
            (word(image + offset + 2) & wiring) == wiring) {
            out = image + offset;
            break;
        }
    }
    if (!out) {
        return false;
    }

    unsigned bank = dir[4] >= 18 ? out[17] : 0;
    unsigned drive = table + data + bank * 160;
    if (bank * 40 + 10u > dir[5] * (unsigned)dir[7] || drive > UINT16_MAX) {
        return false;
    }

    unsigned lanes = port->lanes;
    while (lanes > (caps[2] & 31)) {
        lanes >>= 1;
    }
    unsigned rate = 6;
    if ((uint64_t)hz * 3 > 162000000u * lanes) {
        rate = 10;
    }
    if (!lanes || rate > caps[1] || rate > port->rate || (uint64_t)hz * 3 > 27000000u * rate * lanes) {
        return false;
    }

    unsigned cmp = word(out + 9);
    while (cmp && cmp <= size && size - cmp >= 3 && image[cmp] > rate) {
        cmp += 3;
    }
    if (cmp && (cmp > size || size - cmp < 3)) {
        return false;
    }
    bool enhanced = (caps[2] & 128) != 0;
    unsigned khz = hz / 1000;
    unsigned symbols = rate * 27000;
    unsigned h = (uint64_t)(total - width - 7) * symbols / khz;
    unsigned v = (uint64_t)(width - 25) * symbols / khz;
    unsigned overhead = 3 * enhanced + 12 / lanes;
    if (h < overhead || h - overhead > 65535 || v < 36 / lanes + 4 || v > 0xffffff) {
        return false;
    }
    unsigned ratio = (uint64_t)khz * 300000 / (symbols * lanes);
    *link = (struct Gm206DpLink){.aux = port->aux, .lanes = lanes, .rate = rate, .enhanced = enhanced,
        .power_control = caps[0] >= 0x11, .interval = caps[14] & 127,
        .drive = drive, .before = word(out + 5), .after = word(out + 7),
        .configure = cmp ? word(image + cmp + 1) : 0, .disable = word(out + 15),
        .spread = word(out + 13), .horizontal = h - overhead, .vertical = v - 36 / lanes - 4,
        .watermark = (uint64_t)(100000 - ratio) * 64 * ratio / 10000000000ULL + 6};
    return true;
}

static bool pattern(const struct Gm206HdmiIo* io, unsigned sor, unsigned aux, uint8_t value)
{
    uint32_t source = value ? value * 0x01010101u : 0x10101010;
    uint8_t sink = value ? value | 0x20 : 0;
    return change(io, 0x61c110 + sor * 0x800, 0x1f1f1f1f, source) &&
        gm206Aux(io, aux, 8, 0x102, &sink, 1);
}

static bool powerLanes(const struct Gm206HdmiIo* io, unsigned sor, unsigned mask)
{
    unsigned base = 0x61c000 + sor * 0x800;
    return change(io, base + 0x130, 15, mask) && change(io, base + 0x34, 0, 0x80000000) &&
        waitBits(io, base + 0x34, 0x80000000, 0, 200000);
}

bool stopGm206Dp(const struct Gm206HdmiIo* io, unsigned sor)
{
    return io && io->registers.read32 && io->write32 && io->delay && sor < GM206_MAX_SORS &&
        io->registers.size >= 0x61c134 + sor * 0x800 && powerLanes(io, sor, 0);
}

static bool driveLanes(const struct Gm206HdmiIo* io, unsigned sor, const uint8_t* drive,
    const struct Gm206DpLink* link, const uint8_t* requests)
{
    static const unsigned first[] = {0, 4, 7, 9};
    uint8_t settings[4] = {0};
    unsigned base = 0x61c000 + sor * 0x800;
    unsigned pullup = 0;
    for (unsigned lane = 0; lane < link->lanes; ++lane) {
        unsigned request = (requests[lane / 2] >> (4 * (lane & 1))) & 15;
        unsigned swing = request & 3;
        unsigned emphasis = request >> 2;
        if (swing + emphasis > 3) {
            swing = 3 - emphasis;
        }
        settings[lane] = swing | (emphasis << 3);
        if (swing + emphasis == 3) {
            settings[lane] |= 0x24;
        }

        const uint8_t* levels = drive + 4 * (first[swing] + emphasis);
        unsigned shift = 8 * lane;
        uint32_t mask = 255u << shift;
        if (!change(io, base + 0x118, mask, (uint32_t)levels[1] << shift) ||
            !change(io, base + 0x120, mask, (uint32_t)levels[2] << shift) ||
            !change(io, base + 0x13c, mask, (uint32_t)levels[0] << shift)) {
            return false;
        }
        if ((levels[3] & 15) > pullup) {
            pullup = levels[3] & 15;
        }
    }

    return change(io, base + 0x130, 0xf00, pullup << 8) &&
        gm206Aux(io, link->aux, 8, 0x103, settings, link->lanes);
}

static bool trainPhase(const struct Gm206HdmiIo* io, unsigned sor, const uint8_t* drive,
    const struct Gm206DpLink* link, unsigned phase, uint8_t status[6])
{
    if (!pattern(io, sor, link->aux, phase)) {
        return false;
    }

    unsigned delay = link->interval ? 4000 * link->interval : phase == 1 ? 100 : 400;
    unsigned previous = ~0u;
    unsigned repeats = 0;
    for (unsigned attempt = 0; attempt < (phase == 1 ? 20u : 6u); ++attempt) {
        if (!driveLanes(io, sor, drive, link, status + 4)) {
            return false;
        }
        io->delay(io->timer, delay);
        if (!gm206Aux(io, link->aux, 9, 0x202, status, 6)) {
            return false;
        }

        bool done = phase == 1 || (status[2] & 1);
        for (unsigned lane = 0; lane < link->lanes; ++lane) {
            unsigned bits = (status[lane / 2] >> (4 * (lane & 1))) & 7;
            if (phase == 2 && !(bits & 1)) {
                return false;
            }
            if (!(bits & 1) || (phase == 2 && bits != 7)) {
                done = false;
            }
        }
        if (done) {
            return true;
        }

        unsigned swing = word(status + 4) & 0x3333;
        repeats = swing == previous ? repeats + 1 : 0;
        if (repeats >= 5) {
            break;
        }
        previous = swing;
    }
    return false;
}

bool trainGm206Dp(const struct Gm206HdmiIo* io, const uint8_t* image, unsigned size,
    unsigned sor, const struct Gm206DpLink* link)
{
    if (!io || !io->registers.read32 || !io->write32 || !io->delay || !link || link->aux >= 8 ||
        !image || sor >= GM206_MAX_SORS || io->registers.size < 0x61c140 + sor * 0x800 ||
        link->drive + 40u > size || (link->lanes != 1 && link->lanes != 2 && link->lanes != 4) ||
        (link->rate != 6 && link->rate != 10)) {
        return false;
    }

    unsigned mask = (1u << link->lanes) - 1;
    uint8_t config[] = {link->rate, link->lanes | (link->enhanced ? 128 : 0)};
    uint8_t encoding[] = {0, 1};
    uint8_t status[6] = {0};
    unsigned stride = sor * 0x800;
    bool ok = change(io, 0x612300 + stride, 0x7c0000, (unsigned)link->rate << 18) &&
        change(io, 0x61c10c + stride, 0x401f4000, (mask << 16) | (link->enhanced ? 0x4000 : 0)) &&
        powerLanes(io, sor, mask) && gm206Aux(io, link->aux, 8, 0x100, config, 2) &&
        gm206Aux(io, link->aux, 8, 0x107, encoding, 2) &&
        trainPhase(io, sor, image + link->drive, link, 1, status) &&
        trainPhase(io, sor, image + link->drive, link, 2, status);
    if (!pattern(io, sor, link->aux, 0) || !ok) {
        stopGm206Dp(io, sor);
        return false;
    }
    return true;
}
