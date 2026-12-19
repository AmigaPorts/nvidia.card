/* SPDX-License-Identifier: MIT */
/* Copyright 2013, 2022 Red Hat Inc. See COPYING.MIT.
 * Based on Nouveau nvkm/subdev/devinit/gm200.c and nvkm/falcon/gm200.c.
 * Execute the board's DEVINIT and PRE_OS on the PMU Falcon. */
#include "gm206_post.h"
#include "gm206_firmware.h"

#define PMC_ENABLE 0x200
#define PMC_PMU (1u << 13)
#define PMU 0x10a000

static uint32_t readReg(const struct Gm206HdmiIo* io, unsigned reg)
{
    return io->registers.read32(io->registers.context, reg);
}

static void writeReg(const struct Gm206HdmiIo* io, unsigned reg, uint32_t value)
{
    io->write32(io->registers.context, reg, value);
}

static bool waitReg(const struct Gm206HdmiIo* io, unsigned reg, uint32_t mask, uint32_t expected, unsigned attempts)
{
    do {
        uint32_t value = readReg(io, reg);
        if (value == UINT32_MAX) {
            return false;
        }
        if ((value & mask) == expected) {
            return true;
        }
        io->delay(io->timer, 100);
    } while (--attempts);
    return false;
}

bool resetGm206Pmu(const struct Gm206HdmiIo* io)
{
    uint32_t enabled = readReg(io, PMC_ENABLE);
    if (enabled == UINT32_MAX) {
        return false;
    }
    if (enabled & PMC_PMU) {
        uint32_t itf = readReg(io, PMU + 0x048);
        if (itf == UINT32_MAX) {
            return false;
        }
        writeReg(io, PMU + 0x048, itf & ~3u);
        writeReg(io, PMU + 0x014, UINT32_MAX);
        writeReg(io, PMC_ENABLE, enabled & ~PMC_PMU);
        if (readReg(io, PMC_ENABLE) & PMC_PMU) {
            return false;
        }
    }

    writeReg(io, PMC_ENABLE, enabled | PMC_PMU);
    if (readReg(io, PMC_ENABLE) != (enabled | PMC_PMU)) {
        return false;
    }
    uint32_t mailbox = readReg(io, PMU + 0x040);
    writeReg(io, PMU + 0x040, mailbox);
    if (!waitReg(io, PMU + 0x10c, 6, 0, 100)) {
        return false;
    }
    writeReg(io, PMU + 0x084, readReg(io, 0));
    return true;
}

static uint32_t word(const uint8_t* bytes, unsigned count)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < count; ++i) {
        value |= (uint32_t)bytes[i] << (8 * i);
    }
    return value;
}

static bool fits(unsigned address, unsigned length, unsigned limit, unsigned alignment)
{
    return !(address & (alignment - 1)) && address <= limit && length <= limit - address;
}

static void loadData(const struct Gm206HdmiIo* io, unsigned address, const uint8_t* bytes, unsigned size)
{
    writeReg(io, PMU + 0x1c0, 0x01000000 | address);
    for (unsigned i = 0; i < size; i += 4) {
        unsigned left = size - i;
        writeReg(io, PMU + 0x1c4, word(bytes + i, left < 4 ? left : 4));
    }
}

static bool loadApplication(const struct Gm206HdmiIo* io, const uint8_t* image, const struct Gm206PmuApplication* app,
    unsigned* data_limit)
{
    if (!resetGm206Pmu(io)) {
        return false;
    }
    uint32_t caps = readReg(io, PMU + 0x108);
    unsigned imem = (caps & 0x1ff) << 8;
    *data_limit = (caps & 0x3fe00) >> 1;
    if (caps == UINT32_MAX || !fits(app->boot.address, app->boot.size, imem, 256) ||
        !fits(app->code.address, app->code.size, imem, 256) ||
        !fits(app->data.address, app->data.size, *data_limit, 4) || app->entry >= imem) {
        return false;
    }

    for (unsigned secure = 0; secure <= 1; ++secure) {
        const struct Gm206FirmwareSegment* segment = secure ? &app->code : &app->boot;
        writeReg(io, PMU + 0x180, 0x01000000 | (secure << 28) | segment->address);
        for (unsigned i = 0; i < ((segment->size + 255) & ~255u); i += 4) {
            unsigned count = 0;
            if (i < segment->size) {
                count = segment->size - i;
                if (count > 4) {
                    count = 4;
                }
            }
            if (!(i & 255)) {
                writeReg(io, PMU + 0x188, (segment->address + i) >> 8);
            }
            writeReg(io, PMU + 0x184, count ? word(image + segment->offset + i, count) : 0);
        }
    }

    loadData(io, app->data.address, image + app->data.offset, app->data.size);
    return true;
}

static void execApplication(const struct Gm206HdmiIo* io, uint32_t entry)
{
    writeReg(io, PMU + 0x104, entry);
    writeReg(io, PMU + 0x10c, 0);
    writeReg(io, PMU + 0x100, 2);
}

bool startGm206Preos(const struct Gm206HdmiIo* io, const struct Gm206Preos* preos)
{
    unsigned limit;
    if (!loadApplication(io, preos->image, &preos->app, &limit)) {
        return false;
    }

    execApplication(io, preos->app.entry);
    return true;
}

static bool dmemPointer(const struct Gm206HdmiIo* io, unsigned base, unsigned offset, unsigned limit, unsigned* result)
{
    if (offset > limit || base > limit - offset || !fits(base + offset, 4, limit, 4)) {
        return false;
    }
    writeReg(io, PMU + 0x1c0, base + offset);
    *result = readReg(io, PMU + 0x1c4);
    return *result < limit;
}

enum Gm206ColdResult postGm206(const struct Gm206HdmiIo* io,
    uint8_t (*read8)(void*, uint32_t), void (*write8)(void*, uint32_t, uint8_t), const uint8_t* image, unsigned size)
{
    struct Gm206PostInfo info;
    if (!io || !io->write32 || !io->delay || io->registers.size < PMU + 0x1c8) {
        return GM206_COLD_UNKNOWN;
    }
    enum Gm206PostState state = readGm206PostState(&io->registers, read8, write8, &info);
    if (state != GM206_POST_REQUIRED) {
        return state == GM206_POST_COMPLETE ? GM206_COLD_ALREADY : GM206_COLD_UNKNOWN;
    }

    struct Gm206Firmware fw;
    if (!readGm206Firmware(image, size, &fw)) {
        return GM206_COLD_FIRMWARE;
    }
    unsigned limit, arg, address[2];
    if (!loadApplication(io, image, &fw.devinit, &limit) ||
        !dmemPointer(io, fw.devinit.args, 8, limit, &arg) || !dmemPointer(io, arg, 8, limit, &address[0]) ||
        !dmemPointer(io, arg, 16, limit, &address[1])) {
        return GM206_COLD_PMU;
    }
    const struct Gm206FirmwareRange* blocks[] = {&fw.tables, &fw.scripts};
    for (unsigned j = 0; j < 2; ++j) {
        if (!fits(address[j], blocks[j]->size, limit, 4)) {
            return GM206_COLD_FIRMWARE;
        }
    }
    for (unsigned j = 0; j < 2; ++j) {
        loadData(io, address[j], image + blocks[j]->offset, blocks[j]->size);
    }

    writeReg(io, PMU + 0x040, 0x5000);
    execApplication(io, fw.devinit.entry);
    if (!waitReg(io, PMU + 0x040, 0x2000, 0x2000, 20000)) {
        return GM206_COLD_TIMEOUT;
    }
    if (fw.has_preos) {
        struct Gm206Preos preos = {image, fw.preos};
        if (!startGm206Preos(io, &preos)) {
            return GM206_COLD_PREOS;
        }
    }
    return GM206_COLD_READY;
}

const char* gm206ColdMessage(enum Gm206ColdResult result)
{
    static const char* const messages[] = {
        [GM206_COLD_READY] = "completed",
        [GM206_COLD_ALREADY] = "already initialized",
        [GM206_COLD_UNKNOWN] = "cannot establish POST state",
        [GM206_COLD_FIRMWARE] = "invalid initialization firmware",
        [GM206_COLD_PMU] = "PMU setup failed",
        [GM206_COLD_TIMEOUT] = "DEVINIT timed out",
        [GM206_COLD_PREOS] = "PRE_OS setup failed"
    };
    return messages[result];
}
