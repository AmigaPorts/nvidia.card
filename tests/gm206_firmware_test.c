/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include <string.h>
#include "gm206_firmware.h"

static void put32(uint8_t* p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) {
        p[i] = value >> (i * 8);
    }
}

static void part(uint8_t* p, unsigned blocks, uint8_t type, bool last)
{
    p[0] = 0x55;
    p[1] = 0xaa;
    p[0x18] = 0x20;
    memcpy(p + 0x20, "PCIR", 4);
    p[0x2a] = 0x18;
    p[0x30] = blocks;
    p[0x34] = type;
    p[0x35] = last ? 0x80 : 0;
}

static void descriptor(uint8_t* p)
{
    put32(p, 0x80);
    put32(p + 4, 0x80);
    put32(p + 8, 0x180);
    put32(p + 12, 0x400);
    put32(p + 16, 0x100);
    put32(p + 20, 0x60);
    put32(p + 24, 0x80);
    put32(p + 28, 0xc0);
    put32(p + 32, 0x20);
    put32(p + 36, 0x60);
    put32(p + 40, 0x800);
    put32(p + 44, 0x20);
}

static void makeRom(uint8_t* rom)
{
    part(rom, 1, 0, false);
    part(rom + 512, 1, 3, true);
    // NPDE continues the image chain beyond the last ordinary PCI image.
    memcpy(rom + 512 + 0x40, "NPDE", 4);
    rom[512 + 0x48] = 1;
    part(rom + 1024, 2, 0xe0, true);

    uint8_t* bit = rom + 0x60;
    const uint8_t header[] = {0xff, 0xb8, 'B', 'I', 'T', 0, 0, 1, 12, 6, 2, 0};
    memcpy(bit, header, sizeof(header));
    for (unsigned i = 0; i < sizeof(header) - 1; ++i) {
        bit[11] -= bit[i];
    }
    const uint8_t entries[] = {'p', 2, 4, 0, 0xa0, 0, 'I', 1, 0x1c, 0, 0xa4, 0};
    memcpy(bit + 12, entries, sizeof(entries));
    put32(rom + 0xa0, 0x240);
    put32(rom + 0xa4 + 0x14, 0x00080180);
    put32(rom + 0xa4 + 0x18, 0x00100190);

    uint8_t* table = rom + 1024 + 0x40;
    const uint8_t records[] = {1, 6, 6, 2, 1, 0x30, 4, 1, 0x80, 2, 0, 0, 1, 1, 0x60, 3, 0, 0};
    memcpy(table, records, sizeof(records));
    descriptor(rom + 1024 + 0x80);
    descriptor(rom + 1024 + 0x160);
}

static void rejected(const uint8_t* rom, unsigned size)
{
    struct Gm206Firmware output;
    memset(&output, 0xa5, sizeof(output));
    struct Gm206Firmware before;
    memcpy(&before, &output, sizeof(output));
    assert(!readGm206Firmware(rom, size, &output));
    assert(!memcmp(&before, &output, sizeof(output)));
}

static void checkVoltageTable(void)
{
    uint8_t rom[2048] = {0};
    makeRom(rom);
    const uint8_t token[] = {'P', 2, 16, 0, 0, 1};
    memcpy(rom + 0x60 + 12, token, sizeof(token));
    put32(rom + 0x10c, 0x300);
    uint8_t* table = rom + 1024 + 0x100;
    table[0] = 0x50;
    table[1] = 29;
    table[4] = 2;
    table[6] = 0x11;
    put32(table + 10, 825000);
    put32(table + 14, 1212500);
    put32(table + 18, 1212500 | 0x01000000);
    put32(table + 22, 0xffcf2c);

    put32(rom + 0x36, 0x120);
    uint8_t* dcb = rom + 0x120;
    dcb[0] = 0x41;
    dcb[1] = 0x16;
    dcb[3] = 8;
    put32(dcb + 6, 0x4edcbdcb);
    put32(dcb + 10, 0x160);
    uint8_t* gpio = rom + 0x160;
    const uint8_t pins[] = {0x41, 6, 3, 5, 0, 0,
        35, 115, 0, 0, 0x1f, 1, 7, 0, 0, 0, 0x87, 4, 0, 0, 0x4f};
    memcpy(gpio, pins, sizeof(pins));

    struct Gm206VoltageTable v;
    assert(readGm206VoltageTable(rom, sizeof(rom), &v));
    assert(v.mask == 0x11 && v.inverted == 0x10 && v.pins[4] == 35 && v.pins[0] == 7);
    assert(v.minimum_uv == 825000 && v.maximum_uv == 1212500 && v.base_uv == 1212500 && v.step_uv == -12500);

    table[4] = 3; // PWM
    assert(!readGm206VoltageTable(rom, sizeof(rom), &v));
    table[4] = 2;
    table[6] |= 2; // Missing VSEL1
    assert(!readGm206VoltageTable(rom, sizeof(rom), &v));
    table[6] = 0x11;
    gpio[16] = 35; // Shared pin
    assert(!readGm206VoltageTable(rom, sizeof(rom), &v));
    gpio[16] = 7;
    gpio[17] = 115; // Duplicate VSEL4
    assert(!readGm206VoltageTable(rom, sizeof(rom), &v));
    gpio[17] = 4;
    gpio[20] = 0x6f; // Off state is an input
    assert(!readGm206VoltageTable(rom, sizeof(rom), &v));
    gpio[20] = 0x4f;
    gpio[2] = 255;
    assert(!readGm206VoltageTable(rom, sizeof(rom), &v));
    gpio[2] = 3;
    table[1] = 23;
    assert(!readGm206VoltageTable(rom, sizeof(rom), &v));
    assert(!readGm206VoltageTable(rom, sizeof(rom) - 1, &v));
}

static void checkPerformanceLimits(void)
{
    uint8_t rom[2048] = {0};
    makeRom(rom);

    uint8_t* token = rom + 0x60 + 12;
    const uint8_t power[] = {'P', 2, 0x3c, 0, 0, 1};
    memcpy(token, power, sizeof(power));
    put32(rom + 0x100 + 0x1c, 0x360);
    put32(rom + 0x100 + 0x38, 0x300);

    uint8_t* table = rom + 1024 + 0x100;
    const uint8_t entries[] = {7, 0, 0, 0, 0, 0x34, 0x12, 0, 0,
                               8, 0, 0, 0, 0, 0, 0, 0x78, 0x56};
    table[0] = 0x10;
    table[1] = 23;
    table[2] = 5;
    table[3] = 2;
    table[4] = 2;
    table[5] = 2;
    table[17] = 1;
    memcpy(table + 23, entries, sizeof(entries));

    struct Gm206PerformanceLimits limits = {0};
    assert(readGm206PerformanceLimits(rom, sizeof(rom), &limits));
    assert(limits.rated_pstate == 8 && limits.rated_gpc_limit == 0x5678 && limits.settings_script == 0x560);

    table[17] = 2; // The rated index must lie inside the entries.
    assert(!readGm206PerformanceLimits(rom, sizeof(rom), &limits));
    table[17] = 1;
    table[23 + 9 + 5] = 1; // Multiple populated domains are ambiguous.
    assert(!readGm206PerformanceLimits(rom, sizeof(rom), &limits));
    table[23 + 9 + 5] = 0;
    put32(rom + 0x100 + 0x1c, 0x900);
    assert(!readGm206PerformanceLimits(rom, sizeof(rom), &limits));
    assert(limits.rated_pstate == 8 && limits.rated_gpc_limit == 0x5678 && limits.settings_script == 0x560);

    put32(rom + 0x100 + 0x1c, 0);
    assert(!readGm206PerformanceLimits(rom, sizeof(rom) - 1, &limits));
    assert(readGm206PerformanceLimits(rom, sizeof(rom), &limits) && !limits.settings_script);
}

static void checkBoardClocks(void)
{
    uint8_t rom[2048] = {0};
    makeRom(rom);
    const uint8_t power[] = {'P', 2, 0x3c, 0, 0, 1};
    memcpy(rom + 0x60 + 12, power, sizeof(power));
    put32(rom + 0x100, 0x380);
    put32(rom + 0x138, 0x300);

    // Both pointers skip the EFI image. Boost is row zero, rated is row one.
    uint8_t* limits = rom + 0x500;
    const uint8_t vp[] = {0x10, 23, 5, 2, 1, 2, [16] = 0, 1, [23] = 15, 0, 0, 0, 0, 0xca, 9,
        15, 0, 0, 0, 0, 0x4c, 9};
    memcpy(limits, vp, sizeof(vp));

    // The rated row is neither the first entry nor the last. Its clock
    // word includes a mode flag, and the final row is unused.
    uint8_t* perf = rom + 0x580;
    const uint8_t table[] = {0x40, 35, 32, 4, 9, 3, 0x80, 3, 0xbf, 1,
        [35] = 7, [35 + 44] = 0x95, 1, [35 + 68] = 15, [35 + 70] = 7, 8,
        [35 + 68 + 44] = 0xb1, 0x4d, [35 + 136] = 0xff};
    memcpy(perf, table, sizeof(table));

    struct Gm206PerformanceLimits result;
    assert(readGm206PerformanceLimits(rom, sizeof(rom), &result));
    assert(result.rated_pstate == 15 && result.rated_gpc_limit == 2380);
    assert(result.boost_gpc_limit == 2506 && result.rated_memory_mhz == 3505);
    assert(result.voltage_request == 0x0807);

    limits[16] = 2;
    assert(readGm206PerformanceLimits(rom, sizeof(rom), &result));
    assert(!result.boost_gpc_limit && result.rated_memory_mhz == 3505);
    limits[16] = 0;
    limits[23] = 0xff;
    assert(readGm206PerformanceLimits(rom, sizeof(rom), &result) && !result.boost_gpc_limit);
    limits[23] = 15;

    // Reject invalid or ambiguous optional data without losing the rated clock.
    perf[35] = 15;
    assert(readGm206PerformanceLimits(rom, sizeof(rom), &result) && !result.rated_memory_mhz);
    assert(!result.voltage_request);
    perf[35] = 7;
    perf[8] &= ~8;
    assert(readGm206PerformanceLimits(rom, sizeof(rom), &result) && !result.rated_memory_mhz);
    perf[8] |= 8;
    perf[35 + 68 + 45] |= 0xc0;
    assert(readGm206PerformanceLimits(rom, sizeof(rom), &result) && !result.rated_memory_mhz);
    perf[35 + 68 + 45] = 0x4d;
    perf[5] = 255;
    assert(readGm206PerformanceLimits(rom, sizeof(rom), &result) && !result.rated_memory_mhz);
    assert(result.rated_gpc_limit == 2380 && result.boost_gpc_limit == 2506);
}

static void checkVoltageMap(void)
{
    uint8_t rom[2048] = {0};
    makeRom(rom);
    const uint8_t tokens[] = {'P', 2, 0x38, 0, 0, 1, 'V', 1, 6, 0, 0x40, 1};
    memcpy(rom + 0x60 + 12, tokens, sizeof(tokens));
    put32(rom + 0x120, 0x400);
    put32(rom + 0x134, 0x300);
    put32(rom + 0x140, 0x01800150);
    const uint8_t fields[] = {0x10, 3, 2, 8, 0x40, 0x04, 7, 0x60, 1};
    memcpy(rom + 0x150, fields, sizeof(fields));
    const uint8_t registers[] = {0x10, 13, 2, 0x34, 0xa8, 0x14, 2, [16] = 0x34, 0xa0, 0x14, 2};
    memcpy(rom + 0x180, registers, sizeof(registers));

    // The rated row selects the first two steps. The third belongs to
    // a separate clock range and repeats the first frequency.
    uint8_t* steps = rom + 0x500;
    const uint8_t clocks[] = {0x10, 6, 4, 1, 5, 3, 0xe0, 1, 0, 1,
        0x4c, 9, 0, 1, 1, 0xca, 9, 0, 1, 0, 0x4c, 9, 0, 2, 2};
    memcpy(steps, clocks, sizeof(clocks));
    uint8_t* map = rom + 0x600;
    const uint8_t header[] = {0x20, 15, 34, 3, 0x81};
    memcpy(map, header, sizeof(header));
    uint8_t* boost = map + 15;
    uint8_t* rated = boost + 34;
    uint8_t* adjustment = rated + 34;
    memset(boost, 0, 3 * 34);
    boost[1] = 2;
    rated[1] = 0xff;
    adjustment[0] = 1;
    adjustment[1] = 0xff;
    put32(boost + 2, 950000);
    put32(boost + 6, 1100000);
    put32(rated + 2, 900000);
    put32(rated + 6, 1050000);
    put32(rated + 10, 14000000);
    put32(rated + 14, -4200);
    put32(rated + 18, 11000);

    const struct Gm206PerformanceLimits limits = {
        .rated_pstate = 15, .rated_gpc_limit = 2380, .boost_gpc_limit = 2506
    };
    struct Gm206VoltageMap result;
    assert(readGm206VoltageMap(rom, sizeof(rom), &limits, &result));
    assert(result.version == 1 && result.rated.minimum_uv == 900000 && result.boost.maximum_uv == 1100000);
    assert(result.rated.constant == 14000000 && result.rated.linear == -4200 && result.rated.quadratic == 11000);

    // A P-state request references the maximum of two complete chains.
    // The second chain has a signed thermal adjustment.
    struct Gm206PerformanceLimits state = limits;
    state.voltage_request = 0x0803;
    uint8_t* pair = adjustment + 34;
    map[3] = 4;
    pair[0] = 3;
    pair[1] = 0xff;
    put32(pair + 6, 1212500);
    put32(pair + 10, 1);
    put32(adjustment + 2, 0x003fffff);
    assert(readGm206VoltageMap(rom, sizeof(rom), &state, &result));
    assert(result.state.count == 4 && result.state.terms[0].mode == 3);
    assert(result.state.terms[0].left == 1 && result.state.terms[0].right == 2);
    assert(result.state.terms[2].next == 3 && result.state.terms[3].minimum_uv == -1);

    // The limit indices need not be consecutive. Invalid limit chains
    // must not suppress the independent P-state or clock curves.
    map[7] = 1;
    map[12] = 3;
    map[8] = 0;
    assert(readGm206VoltageMap(rom, sizeof(rom), &state, &result));
    assert(result.limits[0].count == 1 && result.limits[1].count == 4 && result.limits[2].count == 2);
    map[12] = 0xff;
    assert(readGm206VoltageMap(rom, sizeof(rom), &state, &result));
    assert(!result.limits[1].count && result.state.count == 4);
    map[12] = 0;

    pair[11] = 3;
    assert(readGm206VoltageMap(rom, sizeof(rom), &state, &result) && !result.state.count);
    pair[11] = 4;
    assert(readGm206VoltageMap(rom, sizeof(rom), &state, &result) && !result.state.count);
    pair[11] = 0;
    state.voltage_request |= 0x4000;
    assert(readGm206VoltageMap(rom, sizeof(rom), &state, &result) && !result.state.count);
    put32(adjustment + 2, 0);
    map[3] = 3;

    // VMAP mode and signed voltage fields can carry unrelated high bits.
    rated[0] = 0xe0;
    put32(rated + 2, 0x80000000u | 900000);
    put32(rated + 6, 0x40000000u | 1050000);
    put32(adjustment + 6, 0x00400000);
    assert(readGm206VoltageMap(rom, sizeof(rom), &limits, &result));
    assert(result.rated.minimum_uv == 900000 && result.rated.maximum_uv == 1050000);
    assert(result.boost.maximum_uv == 1100000);
    put32(rated + 6, 0x003fffff);
    assert(readGm206VoltageMap(rom, sizeof(rom), &limits, &result) && !result.rated.maximum_uv);
    put32(rated + 6, 1050000);

    // Nonzero thermal adjustments, loops and invalid indices invalidate
    // only the clock using the affected chain.
    put32(adjustment + 6, 12500);
    assert(readGm206VoltageMap(rom, sizeof(rom), &limits, &result));
    assert(result.rated.maximum_uv && !result.boost.maximum_uv);
    put32(adjustment + 6, 0);
    adjustment[1] = 2;
    assert(readGm206VoltageMap(rom, sizeof(rom), &limits, &result) && !result.boost.maximum_uv);
    adjustment[1] = 3;
    assert(readGm206VoltageMap(rom, sizeof(rom), &limits, &result) && !result.boost.maximum_uv);
    steps[9] = 2;
    assert(!readGm206VoltageMap(rom, sizeof(rom), &limits, &result));
    steps[9] = 3;
    assert(!readGm206VoltageMap(rom, sizeof(rom), &limits, &result));
    steps[9] = 1;

    // Do not accept rewired fields or firmware-supplied MMIO addresses.
    rom[0x158] = 0x0d;
    assert(!readGm206VoltageMap(rom, sizeof(rom), &limits, &result));
    rom[0x158] = 1;
    rom[0x184] ^= 4;
    assert(!readGm206VoltageMap(rom, sizeof(rom), &limits, &result));
    rom[0x184] ^= 4;
    map[10] = 1;
    assert(!readGm206VoltageMap(rom, sizeof(rom), &limits, &result));
    map[10] = 0;
    assert(readGm206VoltageMap(rom, sizeof(rom), &limits, &result));
    map[3] = 255;
    assert(!readGm206VoltageMap(rom, sizeof(rom), &limits, &result));
}

int main(void)
{
    checkVoltageMap();
    checkVoltageTable();
    checkPerformanceLimits();
    checkBoardClocks();
    uint8_t rom[2048] = {0};
    makeRom(rom);
    struct Gm206DisplayDirectory directory = {0};
    assert(!readGm206DisplayDirectory(rom, sizeof(rom), &directory));
    uint8_t* token = rom + 0x60 + 12;
    struct Gm206GrConfig config;
    assert(readGm206GrConfig(rom, sizeof(rom), &config) && !config.controls);
    token[0] = 'P';
    token[2] = 0x64;
    put32(rom + 0x100, 0x248);
    put32(rom + 0x448, 0x03020410);
    assert(readGm206GrConfig(rom, sizeof(rom), &config));
    assert(config.offset == 0x44c && config.controls == 2 && config.values == 3);
    put32(rom + 0x100, 0x5fe);
    assert(!readGm206GrConfig(rom, sizeof(rom), &config));
    put32(rom + 0x100, 0x5f0);
    put32(rom + 0x7f0, 0x03020410);
    assert(!readGm206GrConfig(rom, sizeof(rom), &config));
    makeRom(rom);
    token[0] = 'U';
    token[1] = 1;
    put32(rom + 0xa0, 0x100);
    assert(readGm206DisplayDirectory(rom, 512, &directory));
    assert(directory.table == 0x100 && directory.legacy_size == 512);
    assert(!readGm206DisplayDirectory(rom, 511, &directory));
    put32(rom + 0xa0, 510);
    assert(!readGm206DisplayDirectory(rom, sizeof(rom), &directory));
    assert(directory.table == 0x100 && directory.legacy_size == 512);
    makeRom(rom);
    struct Gm206Firmware output;
    assert(readGm206Firmware(rom, sizeof(rom), &output));
    assert(output.devinit.entry == 0x180 && output.devinit.args == 0x400);
    assert(output.devinit.boot.offset == 0x4b0 && output.devinit.boot.address == 0x180 &&
        output.devinit.boot.size == 0x40);
    assert(output.devinit.code.offset == 0x4f0 && output.devinit.code.address == 0x1c0 &&
        output.devinit.code.size == 0x20);
    assert(output.devinit.data.offset == 0x510 && output.devinit.data.address == 0x800 &&
        output.devinit.data.size == 0x20);
    assert(output.has_preos && output.preos.boot.offset == 0x590);
    assert(output.tables.offset == 0x180 && output.tables.size == 8);
    assert(output.scripts.offset == 0x190 && output.scripts.size == 16);

    for (unsigned size = 0; size < sizeof(rom); ++size) {
        rejected(rom, size);
    }
    rejected(0, 0);
    assert(!readGm206Firmware(rom, sizeof(rom), 0));

    rom[0x440 + 3] = 1;
    assert(readGm206Firmware(rom, sizeof(rom), &output) && !output.has_preos);
    rom[0x440 + 3] = 2;
    rom[0x440 + 12] = 4;
    rejected(rom, sizeof(rom));
    rom[0x440 + 12] = 1;
    rom[0x440 + 6] = 0;
    rejected(rom, sizeof(rom));
    rom[0x440 + 6] = 4;
    rom[0x440 + 7] = 2;
    rejected(rom, sizeof(rom));
    rom[0x440 + 7] = 1;

    const struct { unsigned pos; uint32_t value; } invalid[] = {
        {0x60, 0}, {0x68, 0xffffffff}, {0x6d, 0}, {0xa0, 0xfffffffe},
        {0xa4 + 0x14, 0x000801ff}, {0x440, 0x02030401}, {0x440, 0x02060402},
        {0x444, 0}, {0x448, 0x5d1}, {0x480, 0x7f}, {0x484, 0x200}, {0x494, 0x20}, {0x480 + 28, 0x40},
        {0x480 + 16, 0xfffffff0},
        {0x480 + 32, 0xfffffffd}, {0x480 + 36, 0x400}, {0x480 + 40, 0xfffffff0},
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        uint8_t* target = rom + invalid[i].pos;
        uint8_t original[4];
        memcpy(original, target, sizeof(original));
        put32(target, invalid[i].value);
        rejected(rom, sizeof(rom));
        memcpy(target, original, sizeof(original));
    }

    // An EFI payload at the logical offset must never be treated as PMU data.
    rom[512 + 0x4a] = 0x80;
    memcpy(rom + 512 + 0x80, rom + 1024 + 0x80, 0xc0);
    rejected(rom, sizeof(rom));
    return 0;
}
