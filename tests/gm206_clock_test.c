/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_clock.h"
#include "gm206_firmware.h"
#include <assert.h>
#include <stdio.h>

struct Capture {
    uint32_t selector, source, divider, pll, coeff, dvfs, fractional;
    uint32_t memory, mode, ref_coeff, mcoeff;
    unsigned reads, change_after;
    uint32_t gpc_coeff;
};

static uint32_t read32(void* context, uint32_t offset)
{
    struct Capture* c = context;
    ++c->reads;

    switch (offset) {
        case 0x101000:
            return 0x8040009e;
        case 0x137100:
            return c->selector;
        case 0x137160:
            return c->change_after && !--c->change_after ? 0x10000003 : c->source;
        case 0x1371d0:
            return c->divider;
        case 0xe800:
            return c->pll;
        case 0xe804:
            return c->coeff;
        case 0x137120:
            return 3;
        case 0x137140:
            return 0x87100606;
        case 0x137000:
            return 0x30025;
        case 0x137004:
            return c->gpc_coeff ? c->gpc_coeff : 0x00020601;
        case 0x137014:
            return c->dvfs;
        case 0x13700c:
            return c->fractional;
        case 0x1373f4:
            return c->memory;
        case 0x137320:
            return 0;
        case 0x132020:
            return 0x20030001;
        case 0x132024:
            return c->ref_coeff;
        case 0x13202c:
            return c->mode;
        case 0x132030:
            return 0x10000003;
        case 0x132000:
            return 0x98030001;
        case 0x132004:
            return c->mcoeff;
        default:
            assert(0);
            return UINT32_MAX;
    }
}

struct VoltageCapture {
    uint32_t first, second;
    unsigned reads;
    bool unstable;
};

static uint32_t readLine(void* context, uint32_t offset)
{
    struct VoltageCapture* c = context;
    ++c->reads;
    if (offset == 0xd610 + 7 * 4) {
        return c->first;
    }
    assert(offset == 0xd610 + 35 * 4);
    return c->unstable && c->reads == 4 ? c->second ^ 0x1000 : c->second;
}

static void checkVoltageFloor(void)
{
    struct Gm206VoltageTable table = {.mask = 0x1f, .minimum_uv = 825000, .maximum_uv = 1212500,
        .base_uv = 1212500, .step_uv = -12500};

    assert(gm206VoltageFloor(&table, 999813, 988266) == 1000000);
    assert(gm206VoltageFloor(&table, 1000000, 1000001) == 1012500);
    assert(gm206VoltageFloor(&table, 825000, 825000) == 825000);
    assert(gm206VoltageFloor(&table, 1212500, 825000) == 1212500);
    assert(!gm206VoltageFloor(&table, 1212501, 825000));
    assert(!gm206VoltageFloor(&table, 0, 825000));
    assert(!gm206VoltageFloor(&table, 825000, 0));

    table.mask = 0x11;
    table.inverted = 0x10;
    assert(gm206VoltageFloor(&table, 1012501, 825000) == 1200000);
    table.step_uv = 12500;
    table.base_uv = 825000;
    assert(gm206VoltageFloor(&table, 825000, 837501) == 1025000);
    table.maximum_uv = 1024999;
    assert(!gm206VoltageFloor(&table, 825000, 837501));
    table.mask = 0;
    assert(!gm206VoltageFloor(&table, 825000, 825000));
}

static void checkVoltage(void)
{
    struct VoltageCapture capture = {.first = 0x1000, .second = 0};
    struct NvidiaRegisters regs = {&capture, 0x10000, readLine};
    struct Gm206VoltageTable table = {.mask = 0x11, .inverted = 0x10, .pins = {7, 0, 0, 0, 35},
        .minimum_uv = 825000, .maximum_uv = 1212500, .base_uv = 1212500, .step_uv = -12500};
    assert(gm206RequestedVoltage(&regs, &table) == 1000000 && capture.reads == 4);
    capture.second = 0x1000;
    assert(gm206RequestedVoltage(&regs, &table) == 1200000);
    capture.reads = 0;
    capture.unstable = true;
    assert(!gm206RequestedVoltage(&regs, &table));
    capture.unstable = false;
    capture.first = 0x2000;
    assert(!gm206RequestedVoltage(&regs, &table));
    capture.first = 0x40;
    assert(!gm206RequestedVoltage(&regs, &table));
    capture.first = 0xbadf0000;
    assert(!gm206RequestedVoltage(&regs, &table));
    capture.first = 0;
    table.maximum_uv = 1212499;
    assert(!gm206RequestedVoltage(&regs, &table));
    table.step_uv = 12500;
    table.base_uv = 825000;
    capture.first = 0x1000;
    assert(gm206RequestedVoltage(&regs, &table) == 837500);
    regs.size = 0xd610;
    capture.reads = 0;
    assert(!gm206RequestedVoltage(&regs, &table) && !capture.reads);
    table.mask = 0;
    regs.size = 0x10000;
    assert(!gm206RequestedVoltage(&regs, &table) && !capture.reads);
}

struct Calibration {
    unsigned reads;
    uint32_t version, speedo;
    bool unstable;
};

static uint32_t readCalibration(void* context, uint32_t offset)
{
    struct Calibration* c = context;
    assert(offset == 0x0214a0 || offset == 0x0214a8);
    ++c->reads;
    if (offset == 0x0214a0) {
        return c->version;
    }
    return c->speedo + (c->unstable && c->reads == 4);
}

static void checkVoltagePoints(void)
{
    struct Calibration c = {.version = 1, .speedo = 1500};
    struct NvidiaRegisters regs = {&c, 0x0214ac, readCalibration};
    struct Gm206VoltageMap map = {0};
    assert(!readGm206VoltagePoints(&regs, &map).speedo && !c.reads);
    map.version = 1;
    map.rated = (struct Gm206VoltageCurve){968750, 1131250, 19986946, -8221, 14640};
    map.boost = (struct Gm206VoltageCurve){1006250, 1206250, 26531187, -14776, 32083};
    struct Gm206VoltagePoints p = readGm206VoltagePoints(&regs, &map);
    assert(p.speedo == 1500 && p.rated_uv == 1094945 && p.boost_uv == 1158586);
    c.speedo = 2000;
    p = readGm206VoltagePoints(&regs, &map);
    assert(p.rated_uv == map.rated.minimum_uv && p.boost_uv == map.boost.minimum_uv);
    c.speedo = 1;
    p = readGm206VoltagePoints(&regs, &map);
    assert(p.rated_uv == map.rated.maximum_uv && p.boost_uv == map.boost.maximum_uv);

    c.reads = 0;
    c.unstable = true;
    assert(!readGm206VoltagePoints(&regs, &map).speedo);
    c.unstable = false;
    c.version = 2;
    assert(!readGm206VoltagePoints(&regs, &map).speedo);
    c.version = 1;
    c.speedo = 0xbadf5001;
    assert(!readGm206VoltagePoints(&regs, &map).speedo);
    c.speedo = UINT32_MAX;
    assert(!readGm206VoltagePoints(&regs, &map).speedo);
    c.speedo = 0;
    assert(!readGm206VoltagePoints(&regs, &map).speedo);
    --regs.size;
    c.reads = 0;
    assert(!readGm206VoltagePoints(&regs, &map).speedo && !c.reads);
}

static void checkStateVoltage(void)
{
    struct Gm206VoltageMap map = {
        .state.terms = {
            {.mode = 3, .left = 1, .right = 2, .minimum_uv = 825000, .maximum_uv = 1212500},
            {.next = 3, .minimum_uv = 944652, .maximum_uv = 1039298, .coefficient = {14255620, -2607}},
            {.minimum_uv = 960000, .maximum_uv = 960000},
            {.mode = 1, .maximum_uv = 50000, .coefficient = {777970, 0, -44}}
        },
        .state.count = 4
    };

    // The thermal term raises the first chain above the second at 30 C.
    assert(gm206StateVoltage(&map, 2000, 30 * 256) == 970881);
    assert(gm206StateVoltage(&map, 2000, 31 * 256 + 96) == 969958);
    assert(gm206StateVoltage(&map, 2000, 60 * 256) == 960000);
    assert(!gm206StateVoltage(&map, 2000, 0));
    assert(!gm206StateVoltage(&map, 2000, 0x8000));
    assert(!gm206StateVoltage(&map, 0, 30 * 256));
    assert(!gm206VoltageCeiling(&map, 2000, 30 * 256));
    for (unsigned i = 0; i < 3; ++i) {
        map.limits[i] = map.state;
    }
    assert(gm206VoltageCeiling(&map, 2000, 30 * 256) == 970881);
    map.limits[1].terms[0].maximum_uv = 965000;
    assert(gm206VoltageCeiling(&map, 2000, 30 * 256) == 965000);
    assert(gm206VoltageCeiling(&map, 2000, 60 * 256) == 960000);
    map.limits[2].terms[0].left = 4;
    assert(!gm206VoltageCeiling(&map, 2000, 30 * 256));
    assert(gm206StateVoltage(&map, 2000, 30 * 256) == 970881);

    map.state.terms[0].left = 4;
    assert(!gm206StateVoltage(&map, 2000, 30 * 256));
}

static void checkGpcClock(void)
{
    struct Capture c = {.source = 3, .divider = 0x87100002, .pll = 0x01030005, .coeff = 0x05063c01,
        .dvfs = 0xe6001e00, .gpc_coeff = 0x00014201};
    struct NvidiaRegisters regs = {&c, 0x1000000, read32};
    struct Gm206GpcLimits limits = {.reference_mhz = 405, .min_vco_mhz = 1400, .max_vco_mhz = 2800,
        .min_input_mhz = 50, .max_input_mhz = 110, .min_m = 8, .max_m = 8,
        .min_n = 8, .max_n = 255, .min_p = 1, .max_p = 2};
    struct Gm206GpcClock clock;

    assert(readGm206Clocks(&regs).core_khz == 405000);
    assert(calculateGm206GpcClock(&regs, &limits, 2380, &clock));
    assert(clock.m == 8 && clock.n == 47 && clock.p == 1 && clock.sdm == -16);
    assert(clock.core_khz == 1189687);

    // Check the candidate through the live clock decoder using a synthetic
    // locked PLL. The captured bypass coefficient has a different M.
    c.selector = 1;
    c.gpc_coeff = clock.m | (uint32_t)clock.n << 8 | (uint32_t)clock.p << 16;
    c.fractional = (uint8_t)clock.sdm;
    assert(readGm206Clocks(&regs).core_khz == clock.core_khz);
    assert(calculateGm206GpcClock(&regs, &limits, 2506, &clock));
    assert(clock.n == 49 && clock.sdm == 0 && clock.core_khz == 1252968);
    assert(!calculateGm206GpcClock(&regs, &limits, 2801, &clock));
    assert(!calculateGm206GpcClock(&regs, &limits, 699, &clock));
    limits.min_input_mhz = 51;
    assert(!calculateGm206GpcClock(&regs, &limits, 2380, &clock));
    limits.min_input_mhz = 50;
    limits.reference_mhz = 406;
    assert(!calculateGm206GpcClock(&regs, &limits, 2380, &clock));
    limits.reference_mhz = 405;
    c.dvfs = 0;
    assert(!calculateGm206GpcClock(&regs, &limits, 2380, &clock));
    c.dvfs = UINT32_MAX;
    assert(!calculateGm206GpcClock(&regs, &limits, 2380, &clock));
    assert(clock.core_khz == 1252968);
}

int main(void)
{
    checkGpcClock();
    checkStateVoltage();
    checkVoltagePoints();
    checkVoltage();
    checkVoltageFloor();
    // GTX 960 capture during a timedemo. The memory mode was not recorded.
    struct Capture c = {.source = 3, .divider = 0x87100002, .pll = 0x01030005, .coeff = 0x05063c01,
        .memory = 0x11, .ref_coeff = 0x00021d01, .mode = UINT32_MAX};
    struct NvidiaRegisters regs = {&c, 0x1000000, read32};
    struct Gm206Clocks clocks = readGm206Clocks(&regs);
    assert(clocks.core_khz == 405000 && !clocks.memory_khz);

    // Synthetic memory modes with the same coefficient.
    c.mode = 0x100;
    assert(readGm206Clocks(&regs).memory_khz == 405000);
    c.mode = 0;
    assert(readGm206Clocks(&regs).memory_khz == 391500);
    c.memory = 2;
    c.mcoeff = 0x00010801;
    assert(readGm206Clocks(&regs).memory_khz == 3132000);
    c.mcoeff = 0;
    assert(!readGm206Clocks(&regs).memory_khz);

    c.change_after = 2;
    assert(!readGm206Clocks(&regs).core_khz);
    c.selector = 1;
    assert(readGm206Clocks(&regs).core_khz == 607500);
    c.dvfs = 1u << 29;
    c.fractional = 0xf8;
    assert(readGm206Clocks(&regs).core_khz == 632812);
    c.fractional = 0x40;
    assert(!readGm206Clocks(&regs).core_khz);

    c.selector = 0;
    c.coeff = 0;
    assert(!readGm206Clocks(&regs).core_khz);
    c.coeff = 0x05063c01;
    c.pll = 0xbadf5000;
    assert(!readGm206Clocks(&regs).core_khz);
    c.reads = 0;
    regs.size = 0x1373f7;
    clocks = readGm206Clocks(&regs);
    assert(!clocks.core_khz && !clocks.memory_khz && !c.reads);
    puts("GM206 core and memory clock paths, transitions and failed reads passed");
}
