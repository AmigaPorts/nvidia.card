/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gm206_firmware.h"
#include "gm206_post.h"

#define PMU 0x10a000
#define MEM_SIZE 65536

struct Pmu {
    const uint8_t* rom;
    struct Gm206Firmware fw;
    uint8_t imem[MEM_SIZE], dmem[MEM_SIZE];
    unsigned ip, dp, entry, boot0, scratch, pmc, mailbox, tag;
    unsigned resets, starts, writes, entry_writes, ctl_writes, delays;
    bool secure, increment, timeout, scrub_timeout, small_caps;
};

static uint32_t word(const uint8_t* p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t* p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) {
        p[i] = value >> (i * 8);
    }
}

static void verifyBytes(const uint8_t* memory, unsigned address, const uint8_t* bytes, unsigned size, unsigned align)
{
    assert(address <= MEM_SIZE && size <= MEM_SIZE - address);
    assert(memcmp(memory + address, bytes, size) == 0);
    for (unsigned i = size; i % align; ++i) {
        assert(address + i < MEM_SIZE && !memory[address + i]);
    }
}

static uint32_t readReg(void* context, uint32_t reg)
{
    struct Pmu* pmu = context;
    switch (reg) {
    case 0:
        return pmu->boot0;
    case 0x2240c:
        return pmu->scratch;
    case 0x21c04:
        return 1; // Display fuse selects the scratch register for POST detection.
    case 0x200:
        return pmu->pmc;
    case PMU + 0x048:
        return 0x83;
    case PMU + 0x040:
        return pmu->mailbox;
    case PMU + 0x108:
        return pmu->small_caps ? 0x201 : (MEM_SIZE >> 8) | (MEM_SIZE << 1);
    case PMU + 0x10c:
        return pmu->scrub_timeout ? 6 : 0;
    case PMU + 0x1c4:
        assert(!pmu->increment && pmu->dp <= MEM_SIZE - 4);
        return word(pmu->dmem + pmu->dp);
    default:
        assert(0);
        return 0;
    }
}

static void verifyStart(struct Pmu* pmu, const struct Gm206PmuApplication* app)
{
    assert(pmu->entry == app->entry);
    assert(pmu->entry_writes == pmu->starts + 1 && pmu->ctl_writes == pmu->entry_writes);
    verifyBytes(pmu->imem, app->boot.address, pmu->rom + app->boot.offset, app->boot.size, 256);
    verifyBytes(pmu->imem, app->code.address, pmu->rom + app->code.offset, app->code.size, 256);
    verifyBytes(pmu->dmem, app->data.address, pmu->rom + app->data.offset, app->data.size, 4);

    if (pmu->starts == 0) {
        unsigned arg = word(pmu->dmem + app->args + 8);
        assert(arg <= MEM_SIZE - 20);
        unsigned tables = word(pmu->dmem + arg + 8);
        unsigned scripts = word(pmu->dmem + arg + 16);
        verifyBytes(pmu->dmem, tables, pmu->rom + pmu->fw.tables.offset, pmu->fw.tables.size, 4);
        verifyBytes(pmu->dmem, scripts, pmu->rom + pmu->fw.scripts.offset, pmu->fw.scripts.size, 4);
        assert(pmu->mailbox == 0x5000);
        if (!pmu->timeout) {
            pmu->mailbox |= 0x2000;
        }
    }
    ++pmu->starts;
}

static void writeReg(void* context, uint32_t reg, uint32_t value)
{
    struct Pmu* pmu = context;
    const struct Gm206PmuApplication* app = pmu->starts ? &pmu->fw.preos : &pmu->fw.devinit;
    ++pmu->writes;
    switch (reg) {
    case 0x200:
        assert((value & ~0x2000u) == (pmu->pmc & ~0x2000u));
        if (value & 0x2000) {
            assert(!(pmu->pmc & 0x2000));
            memset(pmu->imem, 0xa5, sizeof(pmu->imem));
            memset(pmu->dmem, 0xa5, sizeof(pmu->dmem));
            ++pmu->resets;
        }
        pmu->pmc = value;
        break;
    case PMU + 0x048:
        assert((pmu->pmc & 0x2000) && value == 0x80);
        break;
    case PMU + 0x014:
        assert((pmu->pmc & 0x2000) && value == UINT32_MAX);
        break;
    case PMU + 0x040:
        assert(value == 0x5000 || value == pmu->mailbox);
        pmu->mailbox = value;
        break;
    case PMU + 0x084:
        assert(value == pmu->boot0);
        break;
    case PMU + 0x180:
        pmu->secure = (value & 0x10000000) != 0;
        pmu->ip = pmu->secure ? app->code.address : app->boot.address;
        assert(value == (0x01000000u | (pmu->secure ? 0x10000000u : 0) | pmu->ip));
        pmu->tag = UINT32_MAX;
        break;
    case PMU + 0x188:
        assert(!(pmu->ip % 256) && value == pmu->ip >> 8);
        pmu->tag = value;
        break;
    case PMU + 0x184:
        assert(pmu->tag == pmu->ip >> 8 && pmu->ip <= MEM_SIZE - 4);
        put32(pmu->imem + pmu->ip, value);
        pmu->ip += 4;
        break;
    case PMU + 0x1c0:
        pmu->increment = (value & 0x01000000) != 0;
        pmu->dp = value & ~0x01000000u;
        assert(!(pmu->dp & 3) && pmu->dp <= MEM_SIZE - 4);
        break;
    case PMU + 0x1c4:
        assert(pmu->increment && pmu->dp <= MEM_SIZE - 4);
        put32(pmu->dmem + pmu->dp, value);
        pmu->dp += 4;
        break;
    case PMU + 0x104:
        pmu->entry = value;
        ++pmu->entry_writes;
        break;
    case PMU + 0x10c:
        assert(!value && pmu->entry_writes == pmu->ctl_writes + 1);
        ++pmu->ctl_writes;
        break;
    case PMU + 0x100:
        assert(value == 2 && pmu->resets == pmu->starts + 1);
        verifyStart(pmu, app);
        break;
    default:
        assert(0);
    }
}

static void delay(void* context, unsigned us)
{
    struct Pmu* pmu = context;
    assert(us == 100);
    ++pmu->delays;
}

static void initPmu(struct Pmu* pmu, const uint8_t* rom, unsigned size)
{
    memset(pmu, 0, sizeof(*pmu));
    pmu->rom = rom;
    pmu->boot0 = 0x12600001;
    pmu->pmc = 0x2555;
    assert(readGm206Firmware(rom, size, &pmu->fw));
}

static enum Gm206ColdResult run(struct Pmu* pmu, const uint8_t* rom, unsigned size)
{
    const struct Gm206HdmiIo io = {{pmu, PMU + 0x1c8, readReg}, writeReg, pmu, delay};
    return postGm206(&io, NULL, NULL, rom, size);
}

static void syntheticRom(uint8_t* rom)
{
    const uint8_t bit[] = {0xff, 0xb8, 'B', 'I', 'T', 0, 0, 1, 12, 6, 2, 0,
        'p', 2, 4, 0, 0xb0, 0, 'I', 1, 0x1c, 0, 0xb4, 0};
    const uint8_t table[] = {1, 6, 6, 1, 1, 0x30, 4, 1, 0, 2, 0, 0};
    rom[0] = 0x55;
    rom[1] = 0xaa;
    rom[0x18] = 0x20;
    memcpy(rom + 0x20, "PCIR", 4);
    rom[0x2a] = 0x18;
    rom[0x30] = 4;
    rom[0x35] = 0x80;
    memcpy(rom + 0x60, bit, sizeof(bit));
    for (unsigned i = 0; i < 11; ++i) {
        rom[0x6b] -= bit[i];
    }
    put32(rom + 0xb0, 0x100);
    put32(rom + 0xb4 + 0x14, 0x0003018a);
    put32(rom + 0xb4 + 0x18, 0x0005019b);
    memcpy(rom + 0x100, table, sizeof(table));
    memcpy(rom + 0x18a, "ABCx", 4);
    memcpy(rom + 0x19b, "12345xxx", 8);

    uint8_t* desc = rom + 0x200;
    put32(desc, 0x144);
    put32(desc + 4, 0x144);
    put32(desc + 0x14, 0x103);
    put32(desc + 0x1c, 0x100);
    put32(desc + 0x20, 3);
    put32(desc + 0x24, 0x104);
    put32(desc + 0x2c, 0x3f);
    uint8_t* data = desc + 0x30 + 0x104;
    for (unsigned i = 0; i < 0x144; ++i) {
        desc[0x30 + i] = i ^ 0x57;
    }
    put32(data + 8, 0x10);
    put32(data + 0x18, 0x40);
    put32(data + 0x20, 0x44);
}

int main(int argc, char** argv)
{
    uint8_t rom[2048] = {0};
    syntheticRom(rom);
    struct Pmu pmu;
    initPmu(&pmu, rom, sizeof(rom));
    pmu.scratch = 2;
    assert(run(&pmu, NULL, 0) == GM206_COLD_ALREADY && !pmu.writes);
    pmu.scratch = UINT32_MAX;
    assert(run(&pmu, rom, sizeof(rom)) == GM206_COLD_UNKNOWN && !pmu.writes);
    pmu.scratch = 0;
    pmu.boot0 = 0;
    assert(run(&pmu, rom, sizeof(rom)) == GM206_COLD_UNKNOWN && !pmu.writes);
    pmu.boot0 = 0x12600001;
    assert(run(&pmu, rom, 512) == GM206_COLD_FIRMWARE && !pmu.writes);
    assert(run(&pmu, rom, sizeof(rom)) == GM206_COLD_READY && pmu.starts == 1);

    initPmu(&pmu, rom, sizeof(rom));
    pmu.timeout = true;
    assert(run(&pmu, rom, sizeof(rom)) == GM206_COLD_TIMEOUT && pmu.delays == 20000 && pmu.starts == 1);
    initPmu(&pmu, rom, sizeof(rom));
    pmu.scrub_timeout = true;
    assert(run(&pmu, rom, sizeof(rom)) == GM206_COLD_PMU && pmu.delays == 100 && !pmu.starts);
    initPmu(&pmu, rom, sizeof(rom));
    pmu.small_caps = true;
    assert(run(&pmu, rom, sizeof(rom)) == GM206_COLD_PMU && !pmu.starts);
    initPmu(&pmu, rom, sizeof(rom));
    put32(rom + 0x200 + 0x30 + 0x104 + 0x20, 0xfffc);
    assert(run(&pmu, rom, sizeof(rom)) == GM206_COLD_FIRMWARE && !pmu.starts);

    if (argc == 2) {
        FILE* file = fopen(argv[1], "rb");
        assert(file);
        uint8_t* physical = malloc(GM206_PROM_SIZE);
        assert(physical);
        unsigned size = fread(physical, 1, GM206_PROM_SIZE, file);
        assert(fgetc(file) == EOF && !ferror(file));
        fclose(file);
        initPmu(&pmu, physical, size);
        assert(run(&pmu, physical, size) == GM206_COLD_READY);
        assert(pmu.starts == 1u + pmu.fw.has_preos);
        if (pmu.fw.has_preos) {
            const struct Gm206HdmiIo io = {{&pmu, PMU + 0x1c8, readReg}, writeReg, &pmu, delay};
            const struct Gm206Preos preos = {physical, pmu.fw.preos};
            assert(startGm206Preos(&io, &preos));
            assert(pmu.starts == 3 && pmu.entry == pmu.fw.preos.entry);
        }
        free(physical);
    }
    return 0;
}
