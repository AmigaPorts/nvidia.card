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

// Return the regulator request in microvolts, or zero if it cannot be decoded.
uint32_t gm206RequestedVoltage(const struct NvidiaRegisters* registers, const struct Gm206VoltageTable* table);
