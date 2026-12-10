/* SPDX-License-Identifier: MIT
 * Copyright 2012, 2013, 2014, 2015 Red Hat Inc. See COPYING.MIT.
 * Maxwell context setup follows Nouveau nvkm/engine/gr/ctx{gf100,gf117,
 * gk104,gm107,gm200}.c and gf100.c at fe6ff8d5d675c01793b9f051d16055dd4aa75244.
 */
#include "gm206_grctx.h"
#include "gm206_fifo.h"

enum {
    PAGE = 4096,
    QUEUE_PAGES = 4 + GM206_GR_PUSH_PAGES,
    UPLOAD_PAGES = 4 + GM206_CE_PUSH_PAGES + GM206_UPLOAD_SLOTS,
    GOLDEN_PREFIX = 0x80000,
    POOL_BYTES = 0x20000,
    BUNDLE_BYTES = 0x3000,
    SCRATCH_BYTES = 0x41000,
};

// Keep internal allocations together in one GPU small-page table. This is
// the driver's private address space, independent of BAR1 and CPU addresses.
#define PRIVATE_VA UINT64_C(0x100000000)

struct GrBuffers {
    uint32_t pool, bundle, attributes;
    uint8_t masks[2][2], counts[2][2], smallest;
};

static uint32_t readReg(const struct Gm206HdmiIo* io, uint32_t address)
{
    return io->registers.read32(io->registers.context, address);
}

static void writeReg(const struct Gm206HdmiIo* io, uint32_t address, uint32_t value)
{
    io->write32(io->registers.context, address, value);
}

static bool waitReg(const struct Gm206HdmiIo* io, uint32_t address, uint32_t mask, uint32_t expected)
{
    for (unsigned i = 0; i < 20000; ++i) {
        uint32_t value = readReg(io, address);
        if (value == UINT32_MAX) {
            break;
        }
        if ((value & mask) == expected) {
            return true;
        }
        io->delay(io->timer, 100);
    }
    return false;
}

static uint32_t le32(const uint8_t* p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static unsigned population(unsigned bits)
{
    unsigned count = 0;
    for (; bits; bits &= bits - 1) {
        ++count;
    }
    return count;
}

static bool readPpcs(struct GrBuffers* buffers, const struct Gm206Gr* gr, const struct Gm206HdmiIo* io)
{
    buffers->smallest = 4;
    for (unsigned gpc = 0; gpc < gr->gpcs; ++gpc) {
        unsigned present = 0;
        for (unsigned ppc = 0; ppc < 2; ++ppc) {
            uint32_t raw = readReg(io, 0x500c30 + gpc * 0x8000 + ppc * 4);
            unsigned mask = raw & 0xff;
            if (raw == UINT32_MAX || mask > 15 || (mask & present)) {
                return false;
            }
            present |= mask;
            buffers->masks[gpc][ppc] = mask;
            unsigned count = population(mask);
            buffers->counts[gpc][ppc] = count;
            if (count && count < buffers->smallest) {
                buffers->smallest = count;
            }
        }
        if (population(present) != gr->tpcs[gpc]) {
            return false;
        }
    }
    return true;
}

static uint32_t attributeBytes(const struct Gm206Gr* gr)
{
    return 32 * (0x600 + 0x1800) * gr->total_tpcs;
}

static uint32_t tableBytes(unsigned shift, struct Gm206VramRange pixels)
{
    uint32_t tables = 1;
    if (pixels.size) {
        uint64_t first = pixels.start >> (shift + 10);
        uint64_t last = (pixels.start + pixels.size - 1) >> (shift + 10);
        tables += 5 * (last - first + 1);
    }
    return (8u << (30 - shift)) + tables * (8u << (shift - 2));
}

uint32_t sizeGm206GrContext(const struct Gm206Gr* gr, unsigned shift, struct Gm206VramRange pixels)
{
    if ((pixels.start | pixels.size) & (PAGE - 1) || pixels.start > PRIVATE_VA || pixels.size > PRIVATE_VA - pixels.start ||
        !gr || !gr->powered || gr->context_bytes < 0x100 || (gr->context_bytes & 3) ||
        (shift != 16 && shift != 17) || !gr->gpcs || gr->gpcs > 2 || !gr->total_tpcs || gr->total_tpcs > 8) {
        return 0;
    }

    unsigned total = 0;
    for (unsigned i = 0; i < gr->gpcs; ++i) {
        if (!gr->tpcs[i] || gr->tpcs[i] > 4) {
            return 0;
        }
        total += gr->tpcs[i];
    }
    for (unsigned i = 0; i < total && i < sizeof(gr->tiles); ++i) {
        if (gr->tiles[i] >= gr->gpcs) {
            return 0;
        }
    }
    uint64_t image = ((uint64_t)gr->context_bytes + PAGE - 1) & ~(uint64_t)(PAGE - 1);
    uint64_t size = (1 + QUEUE_PAGES + UPLOAD_PAGES + 1) * PAGE + tableBytes(shift, pixels) +
        GOLDEN_PREFIX + image + POOL_BYTES + BUNDLE_BYTES + attributeBytes(gr) + SCRATCH_BYTES;
    return total == gr->total_tpcs && size < (1u << (shift + 10)) ? (uint32_t)size : 0;
}

static bool validTables(const struct Gm206Blob* files)
{
    const struct Gm206Blob* ctx = files + GM206_GR_CTX;
    const struct Gm206Blob* bundle = files + GM206_GR_BUNDLE;
    const struct Gm206Blob* methods = files + GM206_GR_METHOD;
    if (!ctx->bytes || !ctx->size || ctx->size % 12 || !bundle->bytes || !bundle->size || bundle->size % 8 ||
        !methods->bytes || !methods->size || methods->size % 8) {
        return false;
    }

    for (uint32_t i = 0; i < ctx->size; i += 12) {
        uint32_t address = le32(ctx->bytes + i);
        if (address < 0x400000 || address >= 0x420000 || (address & 3)) {
            return false;
        }
    }
    for (uint32_t i = 0; i < methods->size; i += 8) {
        if (le32(methods->bytes + i) & 0x80000000) {
            return false;
        }
    }
    return true;
}

static bool idle(const struct Gm206HdmiIo* io)
{
    return readReg(io, 0x400700) != UINT32_MAX && waitReg(io, 0x40060c, 1, 0);
}

static bool fecsMethod(const struct Gm206HdmiIo* io, uint32_t method, uint32_t instance, uint32_t success)
{
    uint32_t mailbox = readReg(io, 0x409800);
    if (mailbox == UINT32_MAX) {
        return false;
    }
    uint32_t mask = success * 3;
    writeReg(io, 0x409800, mailbox & ~mask);
    writeReg(io, 0x409500, 0x80000000u | (instance >> 12));
    writeReg(io, 0x409504, method);
    for (unsigned i = 0; i < 20000; ++i) {
        mailbox = readReg(io, 0x409800);
        if (mailbox & mask) {
            return (mailbox & mask) == success;
        }
        io->delay(io->timer, 100);
    }
    return false;
}

// These pairs belong to the initial GR state and the FECS per-channel list.
static void patch(struct Gm206GrContext* ctx, const struct Gm206Memory* mem,
    const struct Gm206HdmiIo* io, uint32_t reg, uint32_t value)
{
    uint32_t entry = ctx->patches + 8 * ctx->patch_count++;
    mem->write32(mem->bar1.context, entry, reg);
    mem->write32(mem->bar1.context, entry + 4, value);
    writeReg(io, reg, value);
}

static void initBuffers(struct Gm206GrContext* ctx, const struct Gm206Memory* mem, const struct Gm206HdmiIo* io,
    const struct Gm206Gr* gr, const struct GrBuffers* buffers)
{
    uint32_t pool = (PRIVATE_VA + buffers->pool) >> 8;
    patch(ctx, mem, io, 0x40800c, pool);
    patch(ctx, mem, io, 0x408010, 0x80000000);
    patch(ctx, mem, io, 0x419004, pool);
    patch(ctx, mem, io, 0x419008, 0);
    patch(ctx, mem, io, 0x4064cc, 0x80000000);
    patch(ctx, mem, io, 0x418e30, 0x80000000);

    uint32_t bundle = (PRIVATE_VA + buffers->bundle) >> 8;
    patch(ctx, mem, io, 0x408004, bundle);
    patch(ctx, mem, io, 0x408008, 0x80000000 | (BUNDLE_BYTES >> 8));
    patch(ctx, mem, io, 0x418e24, bundle);
    patch(ctx, mem, io, 0x418e28, 0x80000000 | (BUNDLE_BYTES >> 8));
    patch(ctx, mem, io, 0x4064c8, 0x01800780);

    uint32_t attr = (PRIVATE_VA + buffers->attributes) >> 12;
    patch(ctx, mem, io, 0x418810, 0x80000000 | attr);
    patch(ctx, mem, io, 0x419848, 0x10000000 | attr);
    patch(ctx, mem, io, 0x419c2c, 0x10000000 | attr);
    patch(ctx, mem, io, 0x405830, 0x04001000);
    patch(ctx, mem, io, 0x4064c4, 0x0400ffff);

    unsigned beta = 0, alpha = 0x600 * gr->total_tpcs;
    for (unsigned gpc = 0; gpc < gr->gpcs; ++gpc) {
        for (unsigned ppc = 0; ppc < 2; ++ppc) {
            unsigned count = buffers->counts[gpc][ppc];
            if (!count) {
                continue;
            }
            unsigned base = 0x503000 + gpc * 0x8000 + ppc * 0x200;
            unsigned beta_count = 0x400 * count;
            patch(ctx, mem, io, base + 0xc0, beta_count);
            patch(ctx, mem, io, base + 0xf4, beta);
            patch(ctx, mem, io, base + 0xe4, 0x1000 * count);
            patch(ctx, mem, io, base + 0xf8, alpha);
            patch(ctx, mem, io, 0x418ea0 + (gpc * 2 + ppc) * 4, ((beta_count / 3) << 16) | beta_count);
            beta += 0x600 * count;
            alpha += 0x1800 * count;
        }
    }
}

static void mapTiles(const struct Gm206Gr* gr, const struct Gm206HdmiIo* io)
{
    uint32_t tiles[6] = {0};
    for (unsigned i = 0; i < gr->total_tpcs; ++i) {
        tiles[i / 6] |= (uint32_t)gr->tiles[i] << ((i % 6) * 5);
    }
    unsigned normalized = gr->total_tpcs, shift = 0;
    while (normalized < 16) {
        normalized *= 2;
        ++shift;
    }
    uint32_t distribution = ((uint32_t)gr->total_tpcs << 8) | gr->row_offset;
    uint32_t remainder = 0;
    for (unsigned i = 1; i < 7; ++i) {
        remainder |= ((1u << (i + 5)) % normalized) << ((i - 1) * 5);
    }
    writeReg(io, 0x418bb8, distribution);
    writeReg(io, 0x41bfd0, distribution | (normalized << 16) | (shift << 21) | ((32u % normalized) << 24));
    writeReg(io, 0x41bfe4, remainder);
    writeReg(io, 0x4078bc, distribution);
    for (unsigned i = 0; i < 6; ++i) {
        writeReg(io, 0x418b08 + 4 * i, tiles[i]);
        writeReg(io, 0x41bf00 + 4 * i, tiles[i]);
        writeReg(io, 0x40780c + 4 * i, tiles[i]);
    }
}

static void mapProcessors(const struct Gm206Gr* gr, const struct GrBuffers* buffers, const struct Gm206HdmiIo* io)
{
    uint32_t dist[2] = {0}, gpcs[2] = {0};
    unsigned sm = 0;
    for (unsigned tpc = 0; tpc < 4; ++tpc) {
        for (unsigned gpc = 0; gpc < gr->gpcs; ++gpc) {
            if (tpc >= gr->tpcs[gpc]) {
                continue;
            }
            unsigned base = 0x504000 + 0x8000 * gpc + 0x800 * tpc;
            writeReg(io, base + 0x698, sm);
            writeReg(io, 0x500c10 + 0x8000 * gpc + 4 * tpc, sm);
            writeReg(io, base + 0x88, sm);
            dist[sm / 4] |= ((gpc << 4) | tpc) << (8 * (sm % 4));
            gpcs[gpc] |= sm << (8 * tpc);
            ++sm;
        }
    }

    uint32_t tpc_counts = 0, tpc_mask = 0, skips = 0;
    for (unsigned gpc = 0; gpc < gr->gpcs; ++gpc) {
        tpc_counts |= (uint32_t)gr->tpcs[gpc] << (4 * gpc);
        tpc_mask |= ((1u << gr->tpcs[gpc]) - 1) << (4 * gpc);
        for (unsigned ppc = 0; ppc < 2; ++ppc) {
            unsigned mask = buffers->masks[gpc][ppc];
            for (unsigned n = buffers->counts[gpc][ppc]; n > buffers->smallest; --n) {
                mask &= mask - 1;
            }
            skips |= (mask ^ buffers->masks[gpc][ppc]) << (8 * gpc);
        }
    }
    for (unsigned i = 0; i < 4; ++i) {
        writeReg(io, 0x405870 + i * 4, i == 0 ? tpc_counts : 0);
        writeReg(io, 0x406028 + i * 4, i == 0 ? tpc_counts : 0);
    }
    mapTiles(gr, io);
    for (unsigned i = 0; i < 8; ++i) {
        writeReg(io, 0x4064d0 + i * 4, i == 0 ? skips : 0);
    }
    writeReg(io, 0x406500, 0);
    writeReg(io, 0x405b00, ((uint32_t)gr->total_tpcs << 8) | gr->gpcs);
    writeReg(io, 0x4041c4, tpc_mask);
    for (unsigned i = 0; i < (sm + 3) / 4; ++i) {
        writeReg(io, 0x405b60 + i * 4, dist[i]);
    }
    for (unsigned i = 0; i < gr->gpcs; ++i) {
        writeReg(io, 0x405ba0 + i * 4, gpcs[i]);
    }
}

static bool loadBundles(const struct Gm206HdmiIo* io, const struct Gm206Blob* bundle)
{
    uint32_t previous = 0;
    writeReg(io, 0x400208, 0x80000000);
    bool ok = true;
    for (uint32_t i = 0; ok && i < bundle->size; i += 8) {
        uint32_t address = le32(bundle->bytes + i);
        uint32_t value = le32(bundle->bytes + i + 4);
        if (!i || previous != value) {
            writeReg(io, 0x400204, value);
            previous = value;
        }
        writeReg(io, 0x400200, address);
        ok = ((address & 0xffff) != 0xe100 || idle(io)) && waitReg(io, 0x400700, 4, 0);
    }
    writeReg(io, 0x400208, 0);
    return ok;
}

static bool programContext(struct Gm206GrContext* ctx, const struct Gm206Gr* gr, const struct GrBuffers* buffers,
    const struct Gm206HdmiIo* io, const struct Gm206Memory* mem, const struct Gm206Blob* files)
{
    const struct Gm206Blob* ctx_regs = files + GM206_GR_CTX;
    for (uint32_t i = 0; i < ctx_regs->size; i += 12) {
        writeReg(io, le32(ctx_regs->bytes + i), le32(ctx_regs->bytes + i + 8));
    }
    if (!idle(io)) {
        return false;
    }

    uint32_t timeout = readReg(io, 0x404154);
    if (timeout == UINT32_MAX) {
        return false;
    }
    writeReg(io, 0x404154, 0);
    initBuffers(ctx, mem, io, gr, buffers);

    static const uint32_t enables[][2] = {
        {0x418c6c, 1}, {0x41980c, 0x10}, {0x41be08, 4}, {0x4064c0, 0x80000000},
        {0x405800, 0x08000000}, {0x419c00, 8}
    };
    bool ok = true;
    for (unsigned i = 0; i < sizeof(enables) / sizeof(*enables); ++i) {
        uint32_t value = readReg(io, enables[i][0]);
        if (value == UINT32_MAX) {
            ok = false;
            break;
        }
        writeReg(io, enables[i][0], value | enables[i][1]);
    }
    if (ok) {
        mapProcessors(gr, buffers, io);
        ok = idle(io) && loadBundles(io, files + GM206_GR_BUNDLE);
    }
    writeReg(io, 0x404154, timeout);
    if (!ok) {
        return false;
    }
    const struct Gm206Blob* methods = files + GM206_GR_METHOD;
    uint32_t previous = 0;
    for (uint32_t i = 0; i < methods->size; i += 8) {
        uint32_t value = le32(methods->bytes + i + 4);
        if (!i || previous != value) {
            writeReg(io, 0x40448c, value);
            previous = value;
        }
        uint32_t method = le32(methods->bytes + i);
        // Keep the winding actually installed in the golden B197 context.
        if (method == ((0x191cu / 4) << 16 | 0xb197)) {
            ctx->legacy_front_face = value == 0x900 || value == 0x901 ? value : 0;
        }
        writeReg(io, 0x404488, 0x80000000 | method);
    }
    writeReg(io, 0x418e94, 0xc4230000);
    writeReg(io, 0x418e4c, 0x70000000);
    uint32_t config = readReg(io, 0x419a3c);
    if (config == UINT32_MAX) {
        return false;
    }
    writeReg(io, 0x419a3c, config & ~0x14u);
    return idle(io);
}

bool buildGm206GrContext(struct Gm206GrContext* ctx, const struct Gm206Gr* gr, const struct Gm206HdmiIo* io,
    const struct Gm206Memory* mem, struct Gm206VramRange owned, struct Gm206VramRange pixels,
    const struct Gm206Blob files[GM206_GR_FILE_COUNT])
{
    if (!ctx || ctx->bound || ctx->ready || !io || !io->write32 || !io->delay || !io->registers.read32 ||
        io->registers.size < 0x510000 || !mem || !mem->write32 || !mem->bar1.read32 || !files || !validTables(files)) {
        return false;
    }

    unsigned shift = gm206VmBigPageShift(&io->registers);
    uint32_t need = sizeGm206GrContext(gr, shift, pixels);
    struct GrBuffers buffers = {0};
    if (!need || (owned.start & (PAGE - 1)) || owned.size < need || owned.start > mem->bar1.size ||
        need > mem->bar1.size - owned.start || pixels.start > mem->bar1.size || pixels.size > mem->bar1.size - pixels.start ||
        (pixels.size && pixels.start < owned.start + need && owned.start < pixels.start + pixels.size) ||
        !readPpcs(&buffers, gr, io)) {
        return false;
    }

    uint32_t start = (uint32_t)owned.start;
    uint32_t page_tables = tableBytes(shift, pixels);
    uint32_t upload_queue = start + (1 + QUEUE_PAGES) * PAGE;
    uint32_t table = upload_queue + UPLOAD_PAGES * PAGE;
    uint32_t working = table + page_tables;
    uint32_t image_size = (gr->context_bytes + PAGE - 1) & ~(PAGE - 1);
    uint32_t image = GOLDEN_PREFIX;
    uint32_t patches = image + image_size;
    buffers.pool = patches + PAGE;
    buffers.bundle = buffers.pool + POOL_BYTES;
    buffers.attributes = buffers.bundle + BUNDLE_BYTES;
    uint32_t scratch = buffers.attributes + attributeBytes(gr);
    uint64_t entries_va = PRIVATE_VA + scratch + SCRATCH_BYTES;
    uint64_t upload_entries_va = entries_va + (2 + GM206_GR_PUSH_PAGES) * PAGE +
        GM206_ASYNC_SLOTS * GM206_WIDE_SLOT_BYTES;
    bool upload_fits = upload_entries_va + (UPLOAD_PAGES - 2) * PAGE <= PRIVATE_VA + (1u << (shift + 10));
    struct Gm206VmMapping mappings[] = {
        {pixels.start, pixels.start, pixels.size, false, GM206_PITCH},
        {PRIVATE_VA, working, patches, false, GM206_PITCH},
        {PRIVATE_VA + patches, working + patches, PAGE + POOL_BYTES + BUNDLE_BYTES, true, GM206_PITCH},
        {PRIVATE_VA + buffers.attributes, working + buffers.attributes, attributeBytes(gr) + SCRATCH_BYTES, false, GM206_PITCH},
        {entries_va, start + 3 * PAGE, (QUEUE_PAGES - 2) * PAGE, false, GM206_PITCH},
        {upload_entries_va, upload_queue + 2 * PAGE, (UPLOAD_PAGES - 2) * PAGE, false, GM206_PITCH},
        {GM206_COLOR_VA + pixels.start, pixels.start, pixels.size, false, GM206_BLOCK},
        {GM206_Z16_VA + pixels.start, pixels.start, pixels.size, false, GM206_Z16},
        {GM206_ZF32_VA + pixels.start, pixels.start, pixels.size, false, GM206_ZF32},
        {GM206_Z24S8_VA + pixels.start, pixels.start, pixels.size, false, GM206_Z24S8}
    };
    struct Gm206Vm vm;
    unsigned first = pixels.size ? 0 : 1;
    unsigned count = pixels.size ? sizeof(mappings) / sizeof(*mappings) : 5;
    if (!upload_fits) {
        for (unsigned i = 5; i + 1 < first + count; ++i) {
            mappings[i] = mappings[i + 1];
        }
        --count;
    }
    if (!buildGm206Vm(mem, table, page_tables, shift, &mappings[first], count, &vm)) {
        return false;
    }
    for (uint32_t offset = 0; offset < (1 + QUEUE_PAGES) * PAGE; offset += 4) {
        mem->write32(mem->bar1.context, start + offset, 0);
    }
    for (uint32_t offset = 0; offset < scratch + SCRATCH_BYTES; offset += 4) {
        mem->write32(mem->bar1.context, working + offset, 0);
    }
    *ctx = (struct Gm206GrContext){
        .instance = start, .queue = start + PAGE, .tables = table, .image = working + image,
        .patches = working + patches, .scratch = working + scratch, .image_va = PRIVATE_VA + image,
        .entries_va = entries_va, .scratch_va = PRIVATE_VA + scratch,
        .upload_queue = upload_fits ? upload_queue : 0,
        .upload_entries_va = upload_fits ? upload_entries_va : 0, .vm = vm
    };
    if (!joinGm206Vm(mem, start, &vm)) {
        return false;
    }
    mem->write32(mem->bar1.context, start + 0x210, (uint32_t)ctx->image_va | 4);
    mem->write32(mem->bar1.context, start + 0x214, ctx->image_va >> 32);
    if (!flushGm206Vm(io, &vm)) {
        return false;
    }

    writeReg(io, 0x404170, 0x12);
    if (!waitReg(io, 0x404170, 0x10, 0)) {
        return false;
    }
    writeReg(io, 0x409614, 0x70);
    io->delay(io->timer, 10);
    writeReg(io, 0x409614, readReg(io, 0x409614) | 0x700);
    io->delay(io->timer, 10);
    readReg(io, 0x409614);
    writeReg(io, 0x404170, 0x10);
    if (!waitReg(io, 0x404170, 0x10, 0)) {
        return false;
    }

    writeReg(io, 0x40802c, 1);
    ctx->bound = true;
    if (!fecsMethod(io, 3, start, 0x10)) {
        return false;
    }
    mem->write32(mem->bar1.context, working + 0x1c, 1);
    if (!programContext(ctx, gr, &buffers, io, mem, files) || !fecsMethod(io, 9, start, 1)) {
        return false;
    }

    uint32_t channel = readReg(io, 0x409b00);
    if (channel == UINT32_MAX) {
        return false;
    }
    writeReg(io, 0x409b00, channel & 0x7fffffffu);
    if (readReg(io, 0x409b00) & 0x80000000) {
        return false;
    }
    ctx->bound = false;
    mem->write32(mem->bar1.context, start + 0x210, 0);
    mem->write32(mem->bar1.context, start + 0x214, 0);

    // One graphics channel currently owns this context. Reuse its saved
    // image in place; the golden prefix and per-channel patch list remain
    // separate. FECS has released the instance before its header is edited.
    uint64_t list_va = PRIVATE_VA + patches;
    mem->write32(mem->bar1.context, ctx->image + 0xf4, 0);
    mem->write32(mem->bar1.context, ctx->image + 0xf8, 0);
    mem->write32(mem->bar1.context, ctx->image + 0x10, ctx->patch_count);
    mem->write32(mem->bar1.context, ctx->image + 0x14, (uint32_t)list_va);
    mem->write32(mem->bar1.context, ctx->image + 0x18, list_va >> 32);
    mem->write32(mem->bar1.context, ctx->image + 0x1c, 1);
    mem->write32(mem->bar1.context, ctx->image + 0x20, 0);
    mem->write32(mem->bar1.context, ctx->image + 0x28, 0);
    mem->write32(mem->bar1.context, ctx->image + 0x2c, 0);
    ctx->ready = flushGm206Vm(io, &vm);
    return ctx->ready;
}
