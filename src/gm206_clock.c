/* SPDX-License-Identifier: MPL-2.0
 * Maxwell clock calculations adapted from nvdriver's maxwell_clock.rs,
 * pmu_level.rs and gm107_clock.rs. See COPYING.MIT and SOURCES.md.
 */
#include "gm206_clock.h"
#include "gm206_firmware.h"

static uint32_t readClock(const struct NvidiaRegisters* regs, unsigned offset)
{
    uint32_t value = regs->read32(regs->context, offset);

    return (value >> 16) == 0xbadf ? UINT32_MAX : value;
}

static uint32_t crystalKHz(const struct NvidiaRegisters* regs)
{
    uint32_t strap = readClock(regs, 0x101000);

    if (strap == UINT32_MAX) {
        return 0;
    }
    if (strap & 0x400000) {
        return strap & 0x40 ? 25000 : 27000;
    }
    return strap & 0x40 ? 14318 : 13500;
}

static uint32_t pllKHz(const struct NvidiaRegisters* regs, unsigned base, uint32_t input)
{
    uint32_t control = readClock(regs, base);
    if (!input || (control & 0x20003) != 0x20001) {
        return 0;
    }

    uint32_t coefficient = readClock(regs, base + 4);
    unsigned m = coefficient & 0xff;
    unsigned n = (coefficient >> 8) & 0xff;
    unsigned post = (coefficient >> 16) & 0x3f;
    if (coefficient == UINT32_MAX || !m || !n) {
        return 0;
    }

    // Only read fractional controls on the route that owns them.
    int fraction = 0;
    if (base == 0x137000) {
        uint32_t dvfs = readClock(regs, 0x137014);
        if (!post || dvfs == UINT32_MAX) {
            return 0;
        }
        if (dvfs & (1u << 29)) {
            uint32_t cfg = readClock(regs, 0x13700c);
            if (cfg == UINT32_MAX) {
                return 0;
            }
            fraction = (int8_t)cfg * 256 + 4096;
        }
    } else if (base == 0x132020) {
        uint32_t mode = readClock(regs, 0x13202c);
        if (mode == UINT32_MAX) {
            return 0;
        }
        if (mode & 0x100) {
            uint32_t sdm = readClock(regs, 0x132030);
            if (sdm == UINT32_MAX) {
                return 0;
            }
            fraction = (int16_t)(sdm >> 16) + 4096;
        }
    } else if (base == 0x132000) {
        if (coefficient & (1u << 28)) {
            post = 2;
        }
    } else {
        post = 1;
    }

    if (fraction < 0 || fraction > 8192) {
        return 0;
    }
    uint64_t value = (uint64_t)input * (n * 8192 + fraction) / (8192 * m * (post ? post : 1));
    return value <= UINT32_MAX ? (uint32_t)value : 0;
}

static uint32_t sourceKHz(const struct NvidiaRegisters* regs, uint32_t crystal, unsigned mux, unsigned divider)
{
    uint32_t source = readClock(regs, mux);
    switch (source & 0x10030003) {
        case 0:
            return crystal;
        case 0x30000:
            return crystal * 4;
    }

    if ((source & 0x10000003) != 3) {
        return 0;
    }
    uint32_t steps = readClock(regs, divider);
    if (steps == UINT32_MAX) {
        return 0;
    }

    unsigned index = (source >> 8) & 1;
    uint32_t input = pllKHz(regs, 0xe800 + index * 0x20, crystal);
    return 2 * input / (2 + ((steps >> (index * 8)) & 63));
}

static uint32_t coreKHz(const struct NvidiaRegisters* regs, uint32_t crystal)
{
    uint32_t select = readClock(regs, 0x137100);
    if (select == UINT32_MAX) {
        return 0;
    }

    // Maxwell's graphics domain runs at twice the shader clock.
    if (select & 1) {
        uint32_t reference = sourceKHz(regs, crystal, 0x137120, 0x137140);
        return pllKHz(regs, 0x137000, reference) / 2;
    }
    return sourceKHz(regs, crystal, 0x137160, 0x1371d0) / 2;
}

static uint32_t memoryKHz(const struct NvidiaRegisters* regs, uint32_t crystal)
{
    unsigned route = readClock(regs, 0x1373f4) & 15;
    if ((route != 1 && route != 2) || (readClock(regs, 0x137320) & 0x30003)) {
        return 0;
    }

    uint32_t reference = pllKHz(regs, 0x132020, crystal);
    return route == 1 ? reference : pllKHz(regs, 0x132000, reference);
}

struct Gm206Clocks readGm206Clocks(const struct NvidiaRegisters* regs)
{
    struct Gm206Clocks clocks = {0};
    if (!regs || !regs->read32 || regs->size < 0x1373f8) {
        return clocks;
    }

    uint32_t crystal = crystalKHz(regs);
    if (!crystal) {
        return clocks;
    }

    // Discard inconsistent readings without waiting for a transition.
    uint32_t core = coreKHz(regs, crystal);
    uint32_t memory = memoryKHz(regs, crystal);
    if (core && core == coreKHz(regs, crystal)) {
        clocks.core_khz = core;
    }
    if (memory && memory == memoryKHz(regs, crystal)) {
        clocks.memory_khz = memory;
    }
    return clocks;
}

// GM107 GPIO output fields per nvdriver gm107_gpio.rs (MIT, see COPYING.MIT).
// Read the programmed output, never the default state in the ROM.
static int readVid(const struct NvidiaRegisters* regs, const struct Gm206VoltageTable* table)
{
    unsigned vid = 0;
    for (unsigned i = 0; i < 8; ++i) {
        if (!(table->mask & (1u << i))) {
            continue;
        }
        unsigned pin = table->pins[i];
        unsigned offset = 0xd610 + 4 * pin;
        if (pin >= 64 || regs->size < offset + 4) {
            return -1;
        }

        uint32_t line = readClock(regs, offset);
        if (line & 0x20ff) {
            // Output disabled or routed to a hardware function.
            return -1;
        }
        vid |= ((line >> 12) & 1u) << i;
    }
    return (vid ^ table->inverted) & table->mask;
}

uint32_t gm206RequestedVoltage(const struct NvidiaRegisters* regs, const struct Gm206VoltageTable* table)
{
    if (!regs || !regs->read32 || !table || !table->mask) {
        return 0;
    }
    int vid = readVid(regs, table);
    if (vid < 0 || vid != readVid(regs, table)) {
        return 0;
    }

    // The base is a 24-bit field and the voltage step is signed.
    int32_t uv = (int32_t)table->base_uv + vid * table->step_uv;
    if (uv <= 0 || (uint32_t)uv < table->minimum_uv || (uint32_t)uv > table->maximum_uv) {
        return 0;
    }
    return (uint32_t)uv;
}

// VMAP 2.0 mode 0 arithmetic from nvdriver vbios_voltage_map_eval.rs at
// e4159100d714 (MIT, COPYING.MIT). A 12-bit speedo bounds both products
// even with full-width signed coefficients. Keep both rounding steps.
static uint32_t curveVoltage(const struct Gm206VoltageCurve* curve, uint32_t speedo)
{
    if (!curve->maximum_uv) {
        return 0;
    }

    int64_t square = ((int64_t)curve->quadratic * speedo * speedo + 5000) / 10000;
    int64_t uv = (curve->constant + (int64_t)curve->linear * speedo + square + 5) / 10;
    if (uv > INT32_MAX || uv < INT32_MIN) {
        return 0;
    }
    if (uv < curve->minimum_uv) {
        return curve->minimum_uv;
    }
    if (uv > curve->maximum_uv) {
        return curve->maximum_uv;
    }
    return uv;
}

struct Gm206VoltagePoints readGm206VoltagePoints(const struct NvidiaRegisters* regs,
    const struct Gm206VoltageMap* map)
{
    struct Gm206VoltagePoints points = {0};
    if (!regs || !regs->read32 || regs->size < 0x0214ac || !map ||
        (!map->rated.maximum_uv && !map->boost.maximum_uv)) {
        return points;
    }

    // Only the two fuse fields validated by readGm206VoltageMap. Leave
    // calibration unavailable on a mismatch rather than assuming a midpoint.
    uint32_t version = readClock(regs, 0x0214a0);
    uint32_t speedo = readClock(regs, 0x0214a8);
    if (version == UINT32_MAX || (version & 7) != map->version ||
        !(speedo & 0xfff) || (speedo & 0xfff) == 0xfff ||
        version != readClock(regs, 0x0214a0) || speedo != readClock(regs, 0x0214a8)) {
        return points;
    }

    points.speedo = speedo & 0xfff;
    points.rated_uv = curveVoltage(&map->rated, points.speedo);
    points.boost_uv = curveVoltage(&map->boost, points.speedo);
    return points;
}
