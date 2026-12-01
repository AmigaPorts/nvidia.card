/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "gm206.h"

enum Gm206ColdResult {
    GM206_COLD_READY,
    GM206_COLD_ALREADY,
    GM206_COLD_UNKNOWN,
    GM206_COLD_FIRMWARE,
    GM206_COLD_PMU,
    GM206_COLD_TIMEOUT,
    GM206_COLD_PREOS
};

enum Gm206ColdResult postGm206(const struct Gm206HdmiIo* io,
    uint8_t (*read8)(void*, uint32_t), void (*write8)(void*, uint32_t, uint8_t), const uint8_t* image, unsigned size);
