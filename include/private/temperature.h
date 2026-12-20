/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "registers.h"

// GM206 uses the GM107 fuse aperture and the G84 temperature sensor.
// See Nouveau nvkm/subdev/{fuse/gm107,therm/g84,therm/gm200}.c (COPYING.MIT).
// Never enable the sensor, change thresholds or take fan control from firmware.
static inline unsigned gm206TemperatureFixed(const struct NvidiaRegisters* registers)
{
    if (!registers || !registers->read32 || registers->size < 0x0212ac ||
        registers->read32(registers->context, 0x0212a8) != 1) {
        return 0;
    }

    uint32_t raw = registers->read32(registers->context, 0x020008);
    if ((raw & 0x8000) || (registers->read32(registers->context, 0x02000c) & 0x80000003u)) {
        return 0;
    }

    // Maxwell's internal temperature channel carries its own validity bits.
    // The raw ADC enable can be clear while the channel is updating.
    // Format checked against nvdriver therm_sensor_vectors.rs (COPYING.MIT).
    if (!(raw & 0x80000000u)) {
        uint32_t sample = registers->read32(registers->context, 0x0200f8);
        if (!(sample & 0x60000000u) || (sample & 0x10000) || (sample >> 16) == 0xbadf) {
            return 0;
        }
        return sample & 0xfff8;
    }

    unsigned value = registers->read32(registers->context, 0x020400);

    return value <= 255 ? value << 8 : 0;
}

static inline unsigned gm206Temperature(const struct NvidiaRegisters* registers)
{
    return gm206TemperatureFixed(registers) >> 8;
}
