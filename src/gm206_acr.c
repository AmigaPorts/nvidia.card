/* SPDX-License-Identifier: MIT
 * Copyright 2016, 2019, 2022 Red Hat Inc. See COPYING.MIT.
 * Falcon DMA binding, HS startup and WPR setup follow Nouveau nvkm/falcon/gm200.c,
 * nvkm/subdev/{acr,pmu}/gm200.c at fe6ff8d5d675c01793b9f051d16055dd4aa75244.
 */
#include "gm206_acr.h"
#include "gm206_channel.h"
#include "gm206_post.h"

#include <string.h>

enum {
    PMU = 0x10a000,
    INTERRUPT_CLEAR = 0x004,
    MAILBOX = 0x040,
    INTERFACE = 0x048,
    BIND_ACK = 0x058,
    CONTEXT_ENABLE = 0x090,
    CPU_CONTROL = 0x100,
    BOOT_VECTOR = 0x104,
    HARDWARE_CONFIG = 0x108,
    IMEM_CONTROL = 0x180,
    IMEM_DATA = 0x184,
    IMEM_TAG = 0x188,
    DMEM_CONTROL = 0x1c0,
    DMEM_DATA = 0x1c4,
    DEBUG_INDEX = 0x200,
    DEBUG_DATA = 0x20c,
    INSTANCE = 0x480,
    SECURITY_MODE = 0xc08,
    DMA_CONTEXTS = 0xe00,
    PAGE = 4096,
    PROGRAM_VA = PAGE,
};

struct AcrLayout {
    uint32_t wpr_size, tables, table_size, instance, load, unload;
    struct Gm206AcrSize size;
};

static bool fitsImage(const struct Gm206HsImage* fw)
{
    return fw->secure_offset <= fw->payload.size && fw->secure_bytes <= fw->payload.size - fw->secure_offset &&
        !(fw->payload.size & 3) && !(fw->signature.size & 3) && !(fw->signature_offset & 3);
}

static bool layoutImages(const struct Gm206Blob* files, struct Gm206GrFirmware* fw, struct AcrLayout* layout)
{
    uint32_t wpr = buildGm206GrWpr(files, 0, NULL, 0);
    if (!wpr || inspectGm206GrFirmware(files, fw) != GM206_GR_FILE_COUNT ||
        !fitsImage(&fw->load) || !fitsImage(&fw->unload) || fw->load.data_bytes < 0x260 ||
        (fw->acr.code.size & 255) || !fw->acr.code.size) {
        return false;
    }

    // The configuration words and the vendor signature occupy distinct DMEM ranges.
    uint32_t sig = fw->load.signature_offset - fw->load.data_offset;
    if (sig < 0x228 && sig + fw->load.signature.size > 0x200) {
        return false;
    }

    uint64_t load_pages = ((uint64_t)fw->load.payload.size + PAGE - 1) & ~(uint64_t)(PAGE - 1);
    uint64_t unload_pages = ((uint64_t)fw->unload.payload.size + PAGE - 1) & ~(uint64_t)(PAGE - 1);
    uint64_t va_end = PROGRAM_VA + load_pages + unload_pages;
    // Reserve room for either firmware-selected MMU page configuration.
    uint64_t table_bytes = 65536 + (((va_end - 1) >> 27) + 1) * 262144;
    uint64_t small_mode = 131072 + (((va_end - 1) >> 26) + 1) * 131072;
    if (table_bytes < small_mode) {
        table_bytes = small_mode;
    }
    uint64_t required = wpr + table_bytes + PAGE + load_pages + unload_pages;
    if (required > UINT32_MAX) {
        return false;
    }
    uint32_t staging = wpr;
    if (staging < fw->load.payload.size) {
        staging = fw->load.payload.size;
    }
    if (staging < fw->unload.payload.size) {
        staging = fw->unload.payload.size;
    }
    *layout = (struct AcrLayout){
        .wpr_size = wpr, .tables = wpr, .table_size = table_bytes, .instance = wpr + table_bytes,
        .load = wpr + table_bytes + PAGE, .unload = wpr + table_bytes + PAGE + load_pages,
        .size = {(uint32_t)required, staging},
    };
    return true;
}

bool sizeGm206Acr(const struct Gm206Blob files[GM206_GR_FILE_COUNT], struct Gm206AcrSize* size)
{
    struct Gm206GrFirmware fw;
    struct AcrLayout layout;
    if (!size || !layoutImages(files, &fw, &layout)) {
        return false;
    }
    *size = layout.size;
    return true;
}

static uint32_t get32(const uint8_t* p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t* p, uint32_t value)
{
    p[0] = value;
    p[1] = value >> 8;
    p[2] = value >> 16;
    p[3] = value >> 24;
}

static void upload(const struct Gm206Memory* mem, uint32_t address, const uint8_t* src, uint32_t size)
{
    for (uint32_t i = 0; i < size; i += 4) {
        mem->write32(mem->bar1.context, address + i, get32(src + i));
    }
}

static void stageProgram(const struct Gm206HsImage* fw, uint8_t* buffer, uint32_t wpr, uint32_t wpr_size,
    uint32_t va, uint32_t descriptor[19])
{
    memcpy(buffer, fw->payload.bytes, fw->payload.size);
    memcpy(buffer + fw->signature_offset, fw->signature.bytes, fw->signature.size);
    if (wpr_size) {
        uint8_t* dmem = buffer + fw->data_offset;
        put32(dmem + 0x200, 1);          // WPR1
        put32(dmem + 0x20c, 2);          // Region descriptor count
        put32(dmem + 0x210, wpr >> 8);
        put32(dmem + 0x214, (wpr + wpr_size) >> 8);
        put32(dmem + 0x218, 1);          // Region ID
        put32(dmem + 0x21c, 0xf);        // Read mask
        put32(dmem + 0x220, 0xc);        // Write mask
        put32(dmem + 0x224, 2);          // Client mask
    }
    descriptor[8] = 1;                   // DMA via the bound GPU address space
    descriptor[9] = va;
    descriptor[11] = fw->normal_offset;
    descriptor[12] = fw->normal_bytes;
    descriptor[13] = fw->secure_offset;
    descriptor[14] = fw->secure_bytes;
    descriptor[16] = va + fw->data_offset;
    descriptor[18] = fw->data_bytes;
}

static uint32_t readPmu(const struct Gm206HdmiIo* io, unsigned reg)
{
    return io->registers.read32(io->registers.context, PMU + reg);
}

static void writePmu(const struct Gm206HdmiIo* io, unsigned reg, uint32_t value)
{
    io->write32(io->registers.context, PMU + reg, value);
}

static bool setPmu(const struct Gm206HdmiIo* io, unsigned reg, uint32_t bits)
{
    uint32_t old = readPmu(io, reg);
    if (old == UINT32_MAX) {
        return false;
    }
    writePmu(io, reg, old | bits);
    return true;
}

static bool waitBind(const struct Gm206HdmiIo* io, unsigned state)
{
    for (unsigned i = 0; i < 100; ++i) {
        writePmu(io, DEBUG_INDEX, 0x30e);
        uint32_t value = readPmu(io, DEBUG_DATA);
        if (value == UINT32_MAX) {
            return false;
        }
        if (((value >> 12) & 7) == state) {
            return true;
        }
        io->delay(io->timer, 100);
    }
    return false;
}

static bool bootProgram(struct Gm206Acr* acr, const struct Gm206HdmiIo* io, const uint32_t descriptor[19])
{
    acr->stage = GM206_ACR_PMU_RESET;
    if (!resetGm206Pmu(io)) {
        return false;
    }
    acr->stage = GM206_ACR_PMU_CONFIG;
    uint32_t caps = readPmu(io, HARDWARE_CONFIG);
    uint32_t imem = (caps & 0x1ff) << 8;
    uint32_t dmem = (caps & 0x3fe00) >> 1;
    if (caps == UINT32_MAX || imem < acr->boot.code.size || dmem < 19 * 4 ||
        !setPmu(io, INTERFACE, 1)) {
        return false;
    }
    const uint8_t dma_targets[] = {4, 0, 4, 5, 6};
    for (unsigned i = 0; i < sizeof(dma_targets); ++i) {
        writePmu(io, DMA_CONTEXTS + i * 4, dma_targets[i]);
    }
    if (!setPmu(io, CONTEXT_ENABLE, 0x10000)) {
        return false;
    }
    writePmu(io, INSTANCE, 0x40000000 | (acr->instance >> 12));
    acr->stage = GM206_ACR_INSTANCE_BIND;
    if (!waitBind(io, 5)) {
        return false;
    }
    writePmu(io, INTERRUPT_CLEAR, 8);
    acr->stage = GM206_ACR_INSTANCE_ACK;
    if (!setPmu(io, BIND_ACK, 2) || !waitBind(io, 0)) {
        return false;
    }

    writePmu(io, IMEM_CONTROL, 0x01000000 | (imem - acr->boot.code.size));
    for (uint32_t i = 0; i < acr->boot.code.size; i += 4) {
        if (!(i & 255)) {
            writePmu(io, IMEM_TAG, (acr->boot.imem_start + i) >> 8);
        }
        writePmu(io, IMEM_DATA, get32(acr->boot.code.bytes + i));
    }
    writePmu(io, DMEM_CONTROL, 0x01000000);
    for (unsigned i = 0; i < 19; ++i) {
        writePmu(io, DMEM_DATA, descriptor[i]);
    }
    writePmu(io, MAILBOX, 0xcafebeef);
    writePmu(io, BOOT_VECTOR, acr->boot.imem_start);
    acr->stage = GM206_ACR_PMU_BOOT;
    writePmu(io, CPU_CONTROL, 2);

    for (unsigned i = 0; i < 20000; ++i) {
        uint32_t control = readPmu(io, CPU_CONTROL);
        if (control == UINT32_MAX) {
            break;
        }
        if (control & 0x10) {
            acr->stage = GM206_ACR_PMU_REPLY;
            acr->mailbox = readPmu(io, MAILBOX);
            acr->mailbox1 = readPmu(io, MAILBOX + 4);
            writePmu(io, INTERRUPT_CLEAR, 0x10);
            return !acr->mailbox;
        }
        io->delay(io->timer, 100);
    }
    acr->mailbox = readPmu(io, MAILBOX);
    acr->mailbox1 = readPmu(io, MAILBOX + 4);
    return false;
}

static bool ownsPreos(const struct Gm206HdmiIo* io, const struct Gm206Preos* preos)
{
    uint32_t instance = readPmu(io, INSTANCE);
    uint32_t cpu = readPmu(io, CPU_CONTROL);
    return preos && preos->image && instance != UINT32_MAX && !(instance & 0x40000000) &&
        cpu != UINT32_MAX && !(cpu & 0x10) && readPmu(io, BOOT_VECTOR) == preos->app.entry;
}

static bool restorePreos(struct Gm206Acr* acr, const struct Gm206HdmiIo* io)
{
    if (!acr->preos) {
        return true;
    }

    // PRE_OS manages the board fans between PMU jobs. Reload it even when
    // authentication times out or the reported WPR does not match.
    acr->preos_running = startGm206Preos(io, acr->preos) && ownsPreos(io, acr->preos);
    return acr->preos_running;
}

bool openGm206Acr(struct Gm206Acr* acr, const struct Gm206HdmiIo* io, const struct Gm206Memory* mem,
    struct Gm206VramRange owned, const struct Gm206Blob files[GM206_GR_FILE_COUNT], uint8_t* buffer, uint32_t capacity)
{
    struct Gm206GrFirmware fw;
    struct AcrLayout layout;
    struct Gm206Vram topology;
    if (!acr || acr->owned || !io || !io->write32 || !io->delay || !io->registers.read32 ||
        io->registers.size < 0x100cd8 || !mem || !mem->write32 || !buffer ||
        !layoutImages(files, &fw, &layout) || capacity < layout.size.staging ||
        owned.size < layout.size.vram || (owned.start & (GM206_WPR_ALIGNMENT - 1)) ||
        owned.start > mem->bar1.size || layout.size.vram > mem->bar1.size - owned.start ||
        !readGm206Vram(&io->registers, &topology) || owned.start < topology.normal.start ||
        owned.start + layout.size.vram > topology.normal.start + topology.normal.size) {
        return false;
    }

    uint64_t first, end;
    if (!readGm206Wpr(io, &first, &end)) {
        return false;
    }
    // At reset a controller may park WPR above the populated VRAM. Leave
    // any pre-existing protection in addressable memory under its owner's control.
    uint64_t physical_end = topology.mixed.start ?
        topology.mixed.start + topology.mixed.size + (1u << 20) : topology.total;
    if (first < end && first < physical_end) {
        return false;
    }
    // This driver targets production-signed GPUs. A debug fuse requires the
    // vendor's other signature. Do not select one based on the input files.
    uint32_t mode = readPmu(io, SECURITY_MODE);
    uint32_t cpu = readPmu(io, CPU_CONTROL);
    unsigned big_page_shift = gm206VmBigPageShift(&io->registers);
    if (!big_page_shift || mode == UINT32_MAX || (mode & 0x100000) || cpu == UINT32_MAX ||
        (acr->preos ? !ownsPreos(io, acr->preos) : !(cpu & 0x10))) {
        return false;
    }
    struct Gm206Acr prepared = {
        .boot = fw.acr, .instance = owned.start + layout.instance, .wpr = owned.start, .wpr_size = layout.wpr_size,
        .physical_end = physical_end, .preos = acr->preos,
    };
    if (buildGm206GrWpr(files, owned.start, buffer, capacity) != layout.wpr_size) {
        return false;
    }
    upload(mem, prepared.wpr, buffer, layout.wpr_size);
    uint32_t va = PROGRAM_VA;
    stageProgram(&fw.load, buffer, prepared.wpr, layout.wpr_size, va, prepared.load);
    upload(mem, owned.start + layout.load, buffer, fw.load.payload.size);
    va += layout.unload - layout.load;
    stageProgram(&fw.unload, buffer, 0, 0, va, prepared.unload);
    upload(mem, owned.start + layout.unload, buffer, fw.unload.payload.size);

    struct Gm206VmMapping mapping = {PROGRAM_VA, owned.start + layout.load, layout.size.vram - layout.load, false, GM206_PITCH};
    for (unsigned i = 0; i < PAGE; i += 4) {
        mem->write32(mem->bar1.context, prepared.instance + i, 0);
    }
    if (!buildGm206Vm(mem, owned.start + layout.tables, layout.table_size, big_page_shift, &mapping, 1, &prepared.vm) ||
        !joinGm206Vm(mem, prepared.instance, &prepared.vm) || !flushGm206Vm(io, &prepared.vm)) {
        return false;
    }

    *acr = prepared;
    acr->owned = true;
    bool authenticated = bootProgram(acr, io, acr->load);
    if (authenticated) {
        acr->stage = GM206_ACR_REGION_CHECK;
    }
    if (!restorePreos(acr, io) || !authenticated || !readGm206Wpr(io, &first, &end) ||
        first != acr->wpr || end != (uint64_t)acr->wpr + acr->wpr_size) {
        return false;
    }
    acr->active = true;
    return true;
}

bool closeGm206Acr(struct Gm206Acr* acr, const struct Gm206HdmiIo* io)
{
    if (!acr || !acr->owned || !io || !io->write32 || !io->delay || !io->registers.read32 ||
        io->registers.size < 0x100cd8) {
        return false;
    }
    if (acr->preos_running && !ownsPreos(io, acr->preos)) {
        return false;
    }

    // Stop a possibly timed-out load before examining its region. If unload
    // fails, keep the WPR allocation and restore the board's PRE_OS for retry.
    acr->preos_running = false;
    uint64_t first, end;
    bool released = resetGm206Pmu(io) && readGm206Wpr(io, &first, &end);
    if (released && first < end && first < acr->physical_end) {
        released = first == acr->wpr && end == (uint64_t)acr->wpr + acr->wpr_size &&
            bootProgram(acr, io, acr->unload) && readGm206Wpr(io, &first, &end) &&
            (first >= end || first >= acr->physical_end);
        if (released && !acr->preos) {
            released = resetGm206Pmu(io);
        }
    }
    if (!restorePreos(acr, io) || !released) {
        return false;
    }
    acr->active = false;
    acr->owned = false;
    return true;
}
