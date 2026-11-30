/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdbool.h>
#include "registers.h"

#define G84_PROM_SIZE 0x100000u

struct G84Output {
    unsigned sor;
    unsigned heads;
    unsigned link;
    unsigned ddc;
};

struct G84Firmware {
    uint64_t vram;
    uint32_t shadow_offset;
    unsigned count;
    struct G84Output outputs[4];
};

bool readG84Firmware(
    const struct NvidiaRegisters* registers, struct G84Firmware* firmware, void (*write32)(void*, uint32_t, uint32_t));
unsigned copyG84Prom(const struct NvidiaRegisters* registers, void (*write32)(void*, uint32_t, uint32_t),
    uint8_t* image, unsigned capacity);

struct G84Init {
    unsigned script_table;
    unsigned scripts;
    unsigned pll_table;
    unsigned conditions;
    unsigned macros;
    unsigned last_script;
    unsigned display_table;
    unsigned groups;
    unsigned group;
};

bool describeG84Init(const uint8_t* image, unsigned size, unsigned strap, struct G84Init* result);

struct G84PllProgram {
    uint32_t mask, control, coefficient;
};

bool calculateG84BootPll(
    const uint8_t* image, unsigned size, unsigned table, uint32_t reg, uint32_t khz, struct G84PllProgram* program);

struct G84Clock {
    uint32_t hz;
    uint8_t na, ma, nb, mb, p;
};

#define G84_PIXEL_CLOCK_COUNT 14
unsigned calculateG84PixelClocks(
    const uint8_t* image, unsigned size, unsigned table, unsigned head, struct G84Clock clocks[G84_PIXEL_CLOCK_COUNT]);
