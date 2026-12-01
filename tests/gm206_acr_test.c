/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_acr.h"
#include "gm206_post.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BASE = 1 << 20, APERTURE = 2 << 20, PMU = 0x10a000 };

struct Device {
    uint32_t mem[APERTURE / 4], writes, selector, low, high, pmc, mailbox, control;
    uint32_t instance, context_state, desc[19], words, imem_words, starts, mode, mmu;
    const struct Gm206GrFirmware* fw;
    unsigned failure, entry, preos_starts;
};

static uint32_t get32(const uint8_t* p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t* p, uint32_t w)
{
    for (unsigned i = 0; i < 4; ++i) {
        p[i] = w >> (8 * i);
    }
}

static uint32_t readMem(void* context, uint32_t address)
{
    struct Device* d = context;
    assert(address < APERTURE && !(address & 3));
    return d->mem[address / 4];
}

static void writeMem(void* context, uint32_t address, uint32_t value)
{
    struct Device* d = context;
    assert(address >= BASE && address < APERTURE && !(address & 3));
    d->mem[address / 4] = value;
    ++d->writes;
}

static uint32_t readReg(void* context, uint32_t reg)
{
    struct Device* d = context;
    switch (reg) {
        case 0: return 0x126010a1;
        case 0x200: return d->pmc;
        case 0x22438:
        case 0x22450:
        case 0x22458: return 1;
        case 0x11020c: return 64;
        case 0x100c80: return d->mmu;
        case 0x100cd4: return d->selector | (d->selector == 2 ? d->low : d->selector == 3 ? d->high : 0);
        case PMU + 0x040: return d->mailbox;
        case PMU + 0x100: return d->control;
        case PMU + 0x104: return d->entry;
        case PMU + 0x108: return 0x10100;
        case PMU + 0x480: return d->instance ? (0x40000000 | d->instance >> 12) : 0;
        case PMU + 0x20c: return d->context_state << 12;
        case PMU + 0xc08: return d->mode;
        default: return 0;
    }
}

static uint32_t translate(struct Device* d, uint32_t va)
{
    uint32_t entry = readMem(d, d->instance + 0x200);
    assert((entry & 0xfff) == (!(d->mmu & 0x800) && (d->mmu & 1) ? 0x800 : 0));
    uint32_t pdb = entry & ~0xfffu;
    uint32_t table = readMem(d, pdb + 4);
    assert((table & 15) == 1);
    uint32_t page = readMem(d, (table & ~15u) * 256 + ((va >> 12) * 8));
    assert((page & 15) == 1);
    return (page & ~15u) * 256 + (va & 4095);
}

static void runFalcon(struct Device* d)
{
    const struct Gm206HsImage* program = d->desc[9] == 4096 ? &d->fw->load : &d->fw->unload;
    assert(d->words == 19 && d->desc[8] == 1 && d->imem_words * 4 == d->fw->acr.code.size);
    assert(d->desc[11] == program->normal_offset && d->desc[12] == program->normal_bytes);
    assert(d->desc[13] == program->secure_offset && d->desc[14] == program->secure_bytes);
    assert(!d->desc[15] && d->desc[16] == d->desc[9] + program->data_offset && d->desc[18] == program->data_bytes);

    uint32_t phys = translate(d, d->desc[9]);
    assert(readMem(d, phys) == get32(program->payload.bytes));
    for (unsigned i = 0; i < program->signature.size; i += 4) {
        assert(readMem(d, phys + i + program->signature_offset) == get32(program->signature.bytes + i));
    }
    if (program == &d->fw->load) {
        uint32_t dmem = translate(d, d->desc[16]);
        assert(readMem(d, dmem + 0x200) == 1 && readMem(d, dmem + 0x20c) == 2);
        d->low = readMem(d, dmem + 0x210);
        d->high = readMem(d, dmem + 0x214) - 0x200;
        assert(d->low == BASE >> 8 && readMem(d, BASE) == 2 && readMem(d, BASE + 20) == 3);
        assert(readMem(d, dmem + 0x218) == 1 && readMem(d, dmem + 0x21c) == 15);
        assert(readMem(d, dmem + 0x220) == 12 && readMem(d, dmem + 0x224) == 2);
    } else if (d->failure != 2) {
        d->low = 0x09000000;
        d->high = 0x09000000;
    }
    d->starts++;
    d->control = d->failure == 3 ? 0 : 0x10;
    d->mailbox = d->failure ? 0x42 : 0;
}

static void writeReg(void* context, uint32_t reg, uint32_t value)
{
    struct Device* d = context;
    switch (reg) {
        case 0x200:
            d->pmc = value;
            if (!(value & 0x2000)) {
                d->control = 0x10;
                d->instance = 0;
            }
            break;
        case 0x100cd4: d->selector = value; break;
        case PMU + 0x040: d->mailbox = value; break;
        case PMU + 0x480:
            assert(value >> 28 == 4);
            d->instance = (value & 0x0fffffff) << 12;
            d->context_state = 5;
            break;
        case PMU + 0x058: d->context_state = 0; break;
        case PMU + 0x180: d->imem_words = 0; break;
        case PMU + 0x184:
            assert(value == get32(d->fw->acr.code.bytes + 4 * d->imem_words));
            ++d->imem_words;
            break;
        case PMU + 0x1c0: d->words = 0; break;
        case PMU + 0x1c4:
            assert(d->words < 19);
            d->desc[d->words++] = value;
            break;
        case PMU + 0x104: d->entry = value; break;
        case PMU + 0x100:
            assert(value == 2);
            if (d->instance) {
                runFalcon(d);
            } else {
                assert(d->entry == 0x40);
                d->control = 0x20;
                ++d->preos_starts;
            }
            break;
    }
}

static void delay(void* context, unsigned us)
{
    (void)context;
    assert(us == 100);
}

static void syntheticFiles(struct Gm206Blob* files)
{
    for (unsigned i = 0; i < GM206_GR_FILE_COUNT; ++i) {
        uint8_t* p = calloc(1728, 1);
        assert(p);
        files[i] = (struct Gm206Blob){p, 1728};
        if (i == GM206_ACR_BL || i == GM206_FECS_BL || i == GM206_GPCCS_BL) {
            uint32_t header[] = {0x3b1d14f0, 1, 0, 24, 64, 512, 16, 0, 0, 256, 256, 256};
            for (unsigned j = 0; j < sizeof(header) / sizeof(header[0]); ++j) {
                put32(p + 4 * j, header[j]);
            }
        } else if (i == GM206_ACR_LOAD || i == GM206_ACR_UNLOAD) {
            uint32_t header[] = {0x3b1d14f0, 1, 0, 24, 160, 1536, 64, 16, 80, 16, 600, 0, 96, 28};
            uint32_t segments[] = {0, 256, 512, 1024, 1, 256, 256};
            for (unsigned j = 0; j < sizeof(header) / sizeof(header[0]); ++j) {
                put32(p + 4 * j, header[j]);
            }
            for (unsigned j = 0; j < sizeof(segments) / sizeof(segments[0]); ++j) {
                put32(p + 96 + 4 * j, segments[j]);
            }
            memset(p + 80, 0x6a + i, 16);
        } else if (i == GM206_FECS_SIG || i == GM206_GPCCS_SIG) {
            files[i].size = 76;
            put32(p + 64, 1);
            put32(p + 72, i == GM206_FECS_SIG ? 2 : 3);
        } else if (i == GM206_GR_METHOD) {
            put32(p, 0xb197);
        }
    }
}

static void loadFiles(const char* root, struct Gm206Blob* files)
{
    for (unsigned i = 0; i < GM206_GR_FILE_COUNT; ++i) {
        char path[512];
        assert(snprintf(path, sizeof(path), "%s/%s", root, gm206GrFileNames[i]) < (int)sizeof(path));
        FILE* file = fopen(path, "rb");
        assert(file && fseek(file, 0, SEEK_END) == 0);
        long len = ftell(file);
        assert(len > 0 && (unsigned long)len <= UINT32_MAX);
        rewind(file);
        uint8_t* bytes = malloc(len);
        assert(bytes && fread(bytes, 1, len, file) == (size_t)len);
        assert(fclose(file) == 0);
        files[i] = (struct Gm206Blob){bytes, (uint32_t)len};
    }
}

int main(int argc, char** argv)
{
    struct Gm206Blob files[GM206_GR_FILE_COUNT];
    if (argc == 2) {
        loadFiles(argv[1], files);
    } else {
        syntheticFiles(files);
    }

    struct Gm206GrFirmware fw;
    assert(inspectGm206GrFirmware(files, &fw) == GM206_GR_FILE_COUNT);
    struct Device* d = calloc(1, sizeof(*d));
    assert(d);
    d->pmc = 0x2000;
    d->mmu = 0x208001;
    d->control = 0x10;
    d->low = d->high = 0x08000000;
    d->fw = &fw;
    struct Gm206Memory mem = {{d, APERTURE, readMem}, writeMem};
    struct Gm206HdmiIo io = {{d, 0x200000, readReg}, writeReg, NULL, delay};
    struct Gm206AcrSize size;
    assert(sizeGm206Acr(files, &size));
    assert(size.vram < APERTURE - BASE);
    uint8_t* staging = malloc(size.staging);
    assert(staging);

    struct Gm206VramRange owned = {BASE, size.vram};
    struct Gm206Acr acr = {0};
    assert(!openGm206Acr(&acr, &io, &mem, owned, files, staging, size.staging - 1));
    d->low = BASE >> 8;
    assert(!openGm206Acr(&acr, &io, &mem, owned, files, staging, size.staging));
    d->low = d->high;
    d->control = 0;
    assert(!openGm206Acr(&acr, &io, &mem, owned, files, staging, size.staging));
    d->control = 0x10;
    d->mmu = UINT32_MAX;
    assert(!openGm206Acr(&acr, &io, &mem, owned, files, staging, size.staging));
    assert(!d->writes && !acr.owned);

    d->mmu = 0x208000;
    assert(openGm206Acr(&acr, &io, &mem, owned, files, staging, size.staging));
    assert(acr.active && acr.owned && !acr.mailbox && d->starts == 1);
    d->failure = 2;
    assert(!closeGm206Acr(&acr, &io) && acr.owned);
    d->failure = 0;
    assert(closeGm206Acr(&acr, &io) && !acr.owned && !acr.active);
    d->failure = 3;
    assert(!openGm206Acr(&acr, &io, &mem, owned, files, staging, size.staging) && acr.owned);
    d->failure = 0;
    assert(closeGm206Acr(&acr, &io) && !acr.owned);
    d->mmu |= 1;
    assert(openGm206Acr(&acr, &io, &mem, owned, files, staging, size.staging));
    assert(acr.vm.big_page_shift == 16);
    assert(closeGm206Acr(&acr, &io));

    // PRE_OS is running after this card was initialized by the driver.
    // Identical CPU status with a foreign boot vector or DMA binding must
    // leave the application running and all reserved memory untouched.
    const uint8_t image[1] = {0};
    struct Gm206Preos preos = {.image = image, .app.entry = 0x40};
    d->control = 0x20;
    uint32_t writes = d->writes;
    assert(!openGm206Acr(&acr, &io, &mem, owned, files, staging, size.staging));
    acr.preos = &preos;
    d->entry = 0x80;
    assert(!openGm206Acr(&acr, &io, &mem, owned, files, staging, size.staging));
    d->entry = 0x40;
    d->instance = 4096;
    assert(!openGm206Acr(&acr, &io, &mem, owned, files, staging, size.staging));
    assert(d->writes == writes && !acr.owned);
    d->instance = 0;
    assert(openGm206Acr(&acr, &io, &mem, owned, files, staging, size.staging));
    assert(acr.preos_running && d->preos_starts == 1 && d->control == 0x20);
    d->entry = 0x80;
    assert(!closeGm206Acr(&acr, &io) && acr.owned && !d->instance);
    d->entry = 0x40;
    d->failure = 2;
    assert(!closeGm206Acr(&acr, &io) && acr.owned && acr.preos_running && d->preos_starts == 2);
    d->failure = 0;
    assert(closeGm206Acr(&acr, &io) && !acr.owned && acr.preos_running && d->preos_starts == 3);
    d->failure = 3;
    assert(!openGm206Acr(&acr, &io, &mem, owned, files, staging, size.staging));
    assert(acr.owned && acr.preos_running && d->control == 0x20 && d->preos_starts == 4);
    d->failure = 0;
    assert(closeGm206Acr(&acr, &io) && !acr.owned && d->preos_starts == 5);
    printf("Verified ACR load, unload, timeout and ownership recovery using %u bytes of VRAM and %u bytes of staging\n",
        size.vram, size.staging);
    free(staging);
    free(d);
    for (unsigned i = 0; i < GM206_GR_FILE_COUNT; ++i) {
        free((void*)files[i].bytes);
    }
    return 0;
}
