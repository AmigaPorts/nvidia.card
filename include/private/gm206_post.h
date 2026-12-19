/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "gm206.h"
#include "gm206_firmware.h"

// The exclusive owner of the PMU may reset it for a new Falcon program.
bool resetGm206Pmu(const struct Gm206HdmiIo* io);

struct Gm206Preos {
    const uint8_t* image;
    struct Gm206PmuApplication app;
};

// Keep the checked ROM image alive for as long as the driver owns this application.
bool startGm206Preos(const struct Gm206HdmiIo* io, const struct Gm206Preos* preos);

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

const char* gm206ColdMessage(enum Gm206ColdResult result);
