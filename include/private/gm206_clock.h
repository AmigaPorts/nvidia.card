/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "registers.h"

// Programmed frequencies, not a measured utilization or power state.
// A zero field means that the corresponding clock could not be decoded.
struct Gm206Clocks {
    uint32_t core_khz;
    uint32_t memory_khz;
};

struct Gm206Clocks readGm206Clocks(const struct NvidiaRegisters* registers);

struct Gm206VoltageTable;
struct Gm206VoltageMap;

// Raw clock-step values, before P-state limits and regulator rounding.
// These are diagnostic values only, never settings for the regulator.
struct Gm206VoltagePoints {
    uint32_t speedo, rated_uv, boost_uv;
};

struct Gm206VoltagePoints readGm206VoltagePoints(const struct NvidiaRegisters* registers,
    const struct Gm206VoltageMap* map);

// Return the regulator request in microvolts, or zero if it cannot be decoded.
uint32_t gm206RequestedVoltage(const struct NvidiaRegisters* registers, const struct Gm206VoltageTable* table);
