/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "gm206.h"

struct Gm206DpLink {
    uint8_t aux, rate, lanes, interval;
    bool enhanced, power_control;
    uint16_t drive, before, after, spread, configure, disable;
    uint16_t horizontal;
    uint32_t vertical;
    uint8_t watermark;
};

bool gm206Aux(const struct Gm206HdmiIo* io, unsigned aux, unsigned command, unsigned address,
    uint8_t* data, unsigned bytes);
bool readGm206DpEdid(const struct Gm206HdmiIo* io, const struct Gm206Hdmi* port, unsigned block, uint8_t* data);
bool planGm206Dp(const uint8_t* image, unsigned size, unsigned table, const struct Gm206Hdmi* port,
    const uint8_t caps[16], unsigned hz, unsigned width, unsigned total, struct Gm206DpLink* link);
bool trainGm206Dp(const struct Gm206HdmiIo* io, const uint8_t* image, unsigned size,
    unsigned sor, const struct Gm206DpLink* link);
bool stopGm206Dp(const struct Gm206HdmiIo* io, unsigned sor);
