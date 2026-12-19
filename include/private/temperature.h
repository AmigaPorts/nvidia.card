/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "registers.h"

// GM206 uses the GM107 fuse aperture and the G84 temperature sensor.
// See Nouveau nvkm/subdev/{fuse/gm107,therm/g84,therm/gm200}.c (COPYING.MIT).
// Never enable the sensor, change thresholds or take fan control from firmware.
static inline unsigned gm206Temperature(const struct NvidiaRegisters* registers)
{
    if (registers->read32(registers->context, 0x0212a8) != 1 ||
        (registers->read32(registers->context, 0x020008) & 0x80008000u) != 0x80000000u ||
        (registers->read32(registers->context, 0x02000c) & 0x80000003u)) {
        return 0;
    }

    unsigned value = registers->read32(registers->context, 0x020400);

    return value <= 255 ? value : 0;
}
