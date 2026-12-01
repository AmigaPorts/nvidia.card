/* SPDX-License-Identifier: MIT
 * Copyright 2012, 2013, 2015 Red Hat Inc. See COPYING.MIT.
 * Register and firmware protocols from Nouveau engine/gr/{gf100,gf117,gk104,gm107,gm200}.c
 * and falcon/v1.c at fe6ff8d5d675c01793b9f051d16055dd4aa75244.
 */
#include "gm206_gr.h"

enum {
    PMC_ENABLE = 0x200,
    PMC_GR = 1u << 12,
    FIFO_ACCESS = 0x400500,
    FECS = 0x409000,
    GPCCS = 0x41a000,
};

static uint32_t readReg(const struct Gm206HdmiIo* io, uint32_t address)
{
    return io->registers.read32(io->registers.context, address);
}

static void writeReg(const struct Gm206HdmiIo* io, uint32_t address, uint32_t value)
{
    io->write32(io->registers.context, address, value);
}

static uint32_t word(const uint8_t* bytes)
{
    return bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static unsigned gpc(unsigned index, unsigned address)
{
    return 0x500000 + index * 0x8000 + address;
}

static bool readLayout(struct Gm206Gr* gr, const struct Gm206HdmiIo* io)
{
    gr->gpcs = readReg(io, FECS + 0x604) & 31;
    if (!gr->gpcs || gr->gpcs > 2) {
        return false;
    }

    unsigned largest = 0;
    gr->total_tpcs = 0;
    for (unsigned i = 0; i < gr->gpcs; ++i) {
        unsigned count = readReg(io, gpc(i, 0x2608)) & 0xff;
        if (!count || count > 4) {
            return false;
        }
        gr->tpcs[i] = count;
        gr->total_tpcs += count;
        if (count > gr->tpcs[largest]) {
            largest = i;
        }
    }

    // Maxwell's full two-GPC geometry has its own distribution. Fused
    // configurations use the weighted mapping based on available TPCs.
    static const uint8_t row_offsets[] = {0, 1, 1, 2, 3, 1, 5, 1, 1};
    gr->row_offset = row_offsets[gr->total_tpcs];
    if (gr->total_tpcs == 8) {
        static const uint8_t tiles[] = {0, 1, 1, 0, 0, 1, 1, 0};
        for (unsigned i = 0; i < 8; ++i) {
            gr->tiles[i] = tiles[i];
        }
        return true;
    }

    int step = gr->tpcs[largest];
    if ((step * gr->gpcs) & 1) {
        step *= 2;
    }
    int denominator = step * gr->gpcs;
    int weight[2], error[2];
    for (unsigned i = 0; i < gr->gpcs; ++i) {
        unsigned unit = largest ^ i;
        weight[i] = gr->tpcs[unit] * denominator / gr->tpcs[largest];
        error[i] = weight[i] + (int)i * step - denominator / 2;
    }
    for (unsigned tile = 0; tile < gr->total_tpcs;) {
        for (unsigned i = 0; i < gr->gpcs && tile < gr->total_tpcs; ++i) {
            if (2 * error[i] >= denominator) {
                gr->tiles[tile++] = largest ^ i;
                error[i] -= denominator;
            }
            error[i] += weight[i];
        }
    }
    return true;
}

static bool initRaster(struct Gm206Gr* gr, const struct Gm206HdmiIo* io)
{
    uint32_t ltcs = readReg(io, 0x100800);
    uint32_t slices = readReg(io, 0x100804);
    uint32_t fbps = readReg(io, 0x12006c);
    uint32_t zrop = readReg(io, 0x408850);
    uint32_t crop = readReg(io, 0x408958);
    if (!readLayout(gr, io) || ltcs == UINT32_MAX || slices == UINT32_MAX || !fbps || fbps > 15 ||
        zrop == UINT32_MAX || crop == UINT32_MAX) {
        return false;
    }

    writeReg(io, gpc(0, 0x3018), 1);
    unsigned banks[2] = {0};
    uint32_t bank_map = 0;
    for (unsigned i = 0; i < gr->total_tpcs; ++i) {
        bank_map |= banks[gr->tiles[i]]++ << (4 * i);
    }
    writeReg(io, 0x418980, bank_map);
    for (unsigned i = 1; i < 4; ++i) {
        writeReg(io, 0x418980 + i * 4, 0);
    }
    uint32_t scale = (0x00800000u + gr->total_tpcs - 1) / gr->total_tpcs;
    for (unsigned i = 0; i < gr->gpcs; ++i) {
        writeReg(io, gpc(i, 0x914), (unsigned)gr->row_offset << 8 | gr->tpcs[i]);
        writeReg(io, gpc(i, 0x910), 0x40000 | gr->total_tpcs);
        writeReg(io, gpc(i, 0x918), scale);
    }
    writeReg(io, 0x41bfd4, scale);
    writeReg(io, 0x4188ac, ltcs);
    writeReg(io, 0x41833c, slices);
    writeReg(io, 0x408850, (zrop & ~15u) | fbps);
    writeReg(io, 0x408958, (crop & ~15u) | fbps);
    return true;
}

bool powerDownGm206Gr(struct Gm206Gr* gr, const struct Gm206HdmiIo* io)
{
    if (!gr || !gr->powered) {
        return false;
    }

    uint32_t enabled = readReg(io, PMC_ENABLE);
    if (enabled == UINT32_MAX) {
        return false;
    }
    writeReg(io, PMC_ENABLE, enabled & ~PMC_GR);
    if (readReg(io, PMC_ENABLE) != (enabled & ~PMC_GR)) {
        return false;
    }
    *gr = (struct Gm206Gr){0};
    return true;
}

static void applyBoardConfig(const struct Gm206HdmiIo* io, const struct Gm206GrConfig* config, const uint8_t* rom)
{
    static const uint32_t regs[][2] = {
        {0x419ed8, 0x419ee0}, {0x419ad0, 0x419ad4}, {0x419ae0, 0x419ae4},
        {0x419af0, 0x419af4}, {0x419af8, 0x419afc},
    };
    for (unsigned i = 0; i < config->controls && i < sizeof(regs) / sizeof(regs[0]); ++i) {
        const uint8_t* controls = rom + config->offset;
        writeReg(io, regs[i][0], word(controls + i * 4));
        const uint8_t* values = controls + config->controls * 4;
        for (unsigned j = 0; j < config->values; ++j) {
            writeReg(io, regs[i][1], word(values + j * 4));
        }
    }
}

bool prepareGm206Gr(struct Gm206Gr* gr, const struct Gm206HdmiIo* io, const struct Gm206Blob* nonctx,
    const struct Gm206GrConfig* config, const uint8_t* rom)
{
    if (!gr || gr->powered || !io || !io->registers.read32 || !io->write32 || !io->delay ||
        io->registers.size < gpc(1, 0x260c) || ((readReg(io, 0) >> 20) & 511) != 0x126 ||
        !nonctx || !nonctx->bytes || !nonctx->size || nonctx->size % 8 || !config || (config->controls && !rom)) {
        return false;
    }

    // Validate the entire list before enabling GR. Only its global and
    // broadcast register apertures belong to this Maxwell firmware table.
    for (uint32_t i = 0; i < nonctx->size; i += 8) {
        uint32_t address = word(nonctx->bytes + i);
        if (address < 0x400000 || address >= 0x420000 || (address & 3)) {
            return false;
        }
    }

    uint32_t enabled = readReg(io, PMC_ENABLE);
    if (enabled & PMC_GR) {
        return false;
    }
    uint32_t mmu = readReg(io, 0x100c80);
    uint32_t debug_ctrl = readReg(io, 0x100cc4);
    uint32_t debug_wr = readReg(io, 0x100cc8);
    uint32_t debug_rd = readReg(io, 0x100ccc);
    if (mmu == UINT32_MAX || debug_ctrl == UINT32_MAX || debug_wr == UINT32_MAX || debug_rd == UINT32_MAX) {
        return false;
    }

    gr->powered = true;
    writeReg(io, PMC_ENABLE, enabled | PMC_GR);
    if (readReg(io, PMC_ENABLE) != (enabled | PMC_GR)) {
        powerDownGm206Gr(gr, io);
        return false;
    }

    uint32_t fifo = readReg(io, FIFO_ACCESS);
    if (fifo == UINT32_MAX) {
        powerDownGm206Gr(gr, io);
        return false;
    }
    writeReg(io, FIFO_ACCESS, fifo & ~0x10001u);
    writeReg(io, 0x418880, mmu & 0xf0001fff);
    writeReg(io, 0x418890, 0);
    writeReg(io, 0x418894, 0);
    writeReg(io, 0x4188b4, debug_wr);
    writeReg(io, 0x4188b8, debug_rd);
    writeReg(io, 0x4188b0, debug_ctrl);

    for (uint32_t i = 0; i < nonctx->size; i += 8) {
        writeReg(io, word(nonctx->bytes + i), word(nonctx->bytes + i + 4));
    }

    // There are no scheduled graphics channels on this newly acquired engine.
    for (unsigned i = 0; i < 20000; ++i) {
        if (readReg(io, 0x400700) == UINT32_MAX) {
            break;
        }
        uint32_t status = readReg(io, 0x40060c);
        if (status == UINT32_MAX) {
            break;
        }
        if (!(status & 1)) {
            applyBoardConfig(io, config, rom);
            if (initRaster(gr, io)) {
                writeReg(io, FIFO_ACCESS, 0x10001);
                return true;
            }
            break;
        }
        io->delay(io->timer, 100);
    }
    powerDownGm206Gr(gr, io);
    return false;
}

static bool startFalcon(const struct Gm206HdmiIo* io, uint32_t base)
{
    uint32_t control = readReg(io, base + 0x100);
    if (control == UINT32_MAX) {
        return false;
    }
    writeReg(io, base + ((control & 0x40) ? 0x130 : 0x100), 2);
    return true;
}

static uint32_t waitMailbox(const struct Gm206HdmiIo* io, uint32_t mask)
{
    for (unsigned i = 0; i < 20000; ++i) {
        uint32_t reply = readReg(io, FECS + 0x800);
        if (reply == UINT32_MAX) {
            break;
        }
        if (reply & mask) {
            return reply;
        }
        io->delay(io->timer, 100);
    }
    return 0;
}

static void sendMethod(const struct Gm206HdmiIo* io, uint32_t method, uint32_t data)
{
    writeReg(io, FECS + 0x800, 0);
    writeReg(io, FECS + 0x500, data);
    writeReg(io, FECS + 0x504, method);
}

bool startGm206GrContextControl(struct Gm206Gr* gr, const struct Gm206HdmiIo* io)
{
    if (!gr || !gr->powered || gr->context_bytes) {
        return false;
    }
    writeReg(io, FECS + 0x800, 0);
    writeReg(io, GPCCS + 0x10c, 0);
    writeReg(io, FECS + 0x10c, 0);
    if (!startFalcon(io, GPCCS) || !startFalcon(io, FECS) || !waitMailbox(io, 1)) {
        return false;
    }

    sendMethod(io, 0x21, 0x7fffffff);
    uint32_t sizes[3];
    static const uint8_t methods[] = {0x10, 0x16, 0x25};
    for (unsigned i = 0; i < 3; ++i) {
        sendMethod(io, methods[i], 0);
        sizes[i] = waitMailbox(io, UINT32_MAX);
        if (!sizes[i]) {
            return false;
        }
    }
    gr->context_bytes = sizes[0];
    gr->zcull_bytes = sizes[1];
    gr->perfmon_bytes = sizes[2];
    return true;
}
