/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "registers.h"
#include <stdbool.h>

// Programmed frequencies, not a measured utilization or power state.
// A zero field means that the corresponding clock could not be decoded.
struct Gm206Clocks {
    uint32_t core_khz;
    uint32_t memory_khz;
};

struct Gm206Clocks readGm206Clocks(const struct NvidiaRegisters* registers);

struct Gm206GpcLimits {
    uint16_t reference_mhz, min_vco_mhz, max_vco_mhz, min_input_mhz, max_input_mhz;
    uint8_t min_m, max_m, min_n, max_n, min_p, max_p;
};

struct Gm206GpcClock {
    uint32_t core_khz;
    uint8_t m, n, p;
    int8_t sdm;
};

bool readGm206GpcLimits(const uint8_t* image, unsigned size, unsigned table, struct Gm206GpcLimits* limits);

// Compute a candidate only. No mux, PLL or voltage changes.
bool calculateGm206GpcClock(const struct NvidiaRegisters* registers, const struct Gm206GpcLimits* limits,
    uint16_t gpc2_mhz, struct Gm206GpcClock* clock);

struct Gm206VoltageTable;
struct Gm206VoltageMap;

// Raw clock-step values, before P-state limits and regulator rounding.
// These are diagnostic values only, never settings for the regulator.
struct Gm206VoltagePoints {
    uint32_t speedo, rated_uv, boost_uv;
};

struct Gm206VoltagePoints readGm206VoltagePoints(const struct NvidiaRegisters* registers,
    const struct Gm206VoltageMap* map);

// Evaluate the rated state's VMAP request at a measured 8.8 C temperature.
// Zero means unavailable. This excludes clock-step and other voltage requests.
uint32_t gm206StateVoltage(const struct Gm206VoltageMap* map, uint32_t speedo, unsigned temperature);

// Smallest of the three VMAP header limits, or zero if any is unknown.
uint32_t gm206VoltageCeiling(const struct Gm206VoltageMap* map, uint32_t speedo, unsigned temperature);

// Lowest GPIO level covering both raw curves. Zero indicates missing data
// or an unreachable level. This does not account for other firmware limits.
uint32_t gm206VoltageFloor(const struct Gm206VoltageTable* table, uint32_t clock_uv, uint32_t state_uv);

// Return the regulator request in microvolts, or zero if it cannot be decoded.
uint32_t gm206RequestedVoltage(const struct NvidiaRegisters* registers, const struct Gm206VoltageTable* table);
