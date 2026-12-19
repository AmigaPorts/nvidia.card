/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_clock.h"
#include <assert.h>
#include <stdio.h>

struct Capture {
    uint32_t selector, source, divider, pll, coeff, dvfs, fractional;
    uint32_t memory, mode, ref_coeff, mcoeff;
    unsigned reads, change_after;
};

static uint32_t read32(void* context, uint32_t offset)
{
    struct Capture* c = context;
    ++c->reads;

    switch (offset) {
        case 0x101000:
            return 0x8040009e;
        case 0x137100:
            return c->selector;
        case 0x137160:
            return c->change_after && !--c->change_after ? 0x10000003 : c->source;
        case 0x1371d0:
            return c->divider;
        case 0xe800:
            return c->pll;
        case 0xe804:
            return c->coeff;
        case 0x137120:
            return 3;
        case 0x137140:
            return 0x87100606;
        case 0x137000:
            return 0x30025;
        case 0x137004:
            return 0x00020601;
        case 0x137014:
            return c->dvfs;
        case 0x13700c:
            return c->fractional;
        case 0x1373f4:
            return c->memory;
        case 0x137320:
            return 0;
        case 0x132020:
            return 0x20030001;
        case 0x132024:
            return c->ref_coeff;
        case 0x13202c:
            return c->mode;
        case 0x132030:
            return 0x10000003;
        case 0x132000:
            return 0x98030001;
        case 0x132004:
            return c->mcoeff;
        default:
            assert(0);
            return UINT32_MAX;
    }
}

int main(void)
{
    // GTX 960 capture during a timedemo. The memory mode was not recorded.
    struct Capture c = {.source = 3, .divider = 0x87100002, .pll = 0x01030005, .coeff = 0x05063c01,
        .memory = 0x11, .ref_coeff = 0x00021d01, .mode = UINT32_MAX};
    struct NvidiaRegisters regs = {&c, 0x1000000, read32};
    struct Gm206Clocks clocks = readGm206Clocks(&regs);
    assert(clocks.core_khz == 405000 && !clocks.memory_khz);

    // Synthetic memory modes with the same coefficient.
    c.mode = 0x100;
    assert(readGm206Clocks(&regs).memory_khz == 405000);
    c.mode = 0;
    assert(readGm206Clocks(&regs).memory_khz == 391500);
    c.memory = 2;
    c.mcoeff = 0x00010801;
    assert(readGm206Clocks(&regs).memory_khz == 3132000);
    c.mcoeff = 0;
    assert(!readGm206Clocks(&regs).memory_khz);

    c.change_after = 2;
    assert(!readGm206Clocks(&regs).core_khz);
    c.selector = 1;
    assert(readGm206Clocks(&regs).core_khz == 607500);
    c.dvfs = 1u << 29;
    c.fractional = 0xf8;
    assert(readGm206Clocks(&regs).core_khz == 632812);
    c.fractional = 0x40;
    assert(!readGm206Clocks(&regs).core_khz);

    c.selector = 0;
    c.coeff = 0;
    assert(!readGm206Clocks(&regs).core_khz);
    c.coeff = 0x05063c01;
    c.pll = 0xbadf5000;
    assert(!readGm206Clocks(&regs).core_khz);
    c.reads = 0;
    regs.size = 0x1373f7;
    clocks = readGm206Clocks(&regs);
    assert(!clocks.core_khz && !clocks.memory_khz && !c.reads);
    puts("GM206 core and memory clock paths, transitions and failed reads passed");
}
