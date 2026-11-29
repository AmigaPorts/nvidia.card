/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdbool.h>
#include "registers.h"

struct G84Output {
    unsigned sor;
    unsigned heads;
    unsigned link;
    unsigned ddc;
};

struct G84Firmware {
    uint64_t vram;
    unsigned count;
    struct G84Output outputs[4];
};

bool readG84Firmware(
    const struct NvidiaRegisters* registers, struct G84Firmware* firmware, void (*write32)(void*, uint32_t, uint32_t));
