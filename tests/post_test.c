/* SPDX-License-Identifier: MPL-2.0 */
#include "post.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct Bus {
    struct {
        uint32_t reg, value;
    } words[512];
    unsigned count, writes, clocks, resets;
    uint8_t cr[256], misc;
};

static uint32_t readReg(void* context, uint32_t reg)
{
    struct Bus* bus = context;
    for (unsigned i = 0; i < bus->count; ++i) {
        if (bus->words[i].reg == reg) {
            return bus->words[i].value;
        }
    }
    return 0;
}

static void writeReg(void* context, uint32_t reg, uint32_t value)
{
    struct Bus* bus = context;
    ++bus->writes;
    unsigned i = 0;
    while (i < bus->count && bus->words[i].reg != reg) {
        ++i;
    }
    if (i == bus->count) {
        assert(i < sizeof(bus->words) / sizeof(bus->words[0]));
        ++bus->count;
    }
    bus->words[i].reg = reg;
    bus->words[i].value = value;
}

static uint8_t readIndex(void* context, unsigned port, unsigned index)
{
    assert(port == 0x3d4 && index < 256);
    return ((struct Bus*)context)->cr[index];
}

static void writeIndex(void* context, unsigned port, unsigned index, uint8_t value)
{
    assert(port == 0x3d4 && index < 256);
    ((struct Bus*)context)->cr[index] = value;
}

static bool maskPort(void* context, unsigned port, uint8_t preserve, uint8_t value)
{
    assert(port == 0x3c3);
    struct Bus* bus = context;
    bus->misc = (bus->misc & preserve) | value;
    return true;
}

static bool clockRequest(void* context, uint32_t reg, uint32_t khz)
{
    struct Bus* bus = context;
    assert(reg && khz);
    ++bus->clocks;
    return true;
}

static bool resetGpio(void* context)
{
    ++((struct Bus*)context)->resets;
    return true;
}

static void delay(void* context, unsigned us)
{
    (void)context;
    (void)us;
}

int main(int argc, char** argv)
{
    struct Bus bus = {0};
    struct G84PostIo io = {&bus, readReg, writeReg, readIndex, writeIndex, maskPort, clockRequest, resetGpio, delay};
    unsigned failure = 0;
    /* BIT I/M directory, script table, MMIO condition, main, subroutine and final script. */
    uint8_t image[160] = {
        0xff,
        0xb8,
        'B',
        'I',
        'T',
        0,
        0,
        1,
        12,
        6,
        2,
        0,
        'I',
        1,
        16,
        0,
        32,
        0,
        'M',
        1,
        5,
        0,
        48,
        0,
        [32] = 56,
        [38] = 68,
        [46] = 124,
        [50] = 1,
        [56] = 80,
        0,
        0,
        0,
        112,
        0,
        [68] = 0x14,
        0,
        0,
        0,
        1,
        0,
        0,
        0,
        1,
        0,
        0,
        0,
        [80] = 0x75,
        0,
        0x6b,
        2,
        0x38,
        0x33,
        3,
        0x6b,
        2,
        0x36,
        0x72,
        0x71,
        [112] = 0x7a,
        0x10,
        0,
        0,
        0,
        0x12,
        0,
        0,
        0,
        0x71,
        [124] = 0x90,
        0x10,
        0,
        0,
        0,
        0x18,
        0,
        0,
        0,
        0x71,
    };
    for (unsigned i = 0; i < 11; ++i) {
        image[11] -= image[i];
    }
    assert(runG84Post(image, sizeof(image), 0, &io, &failure));
    assert(bus.writes == 4 && readReg(&bus, 0x18) == 0x12);
    writeReg(&bus, 0x14, 1);
    bus.writes = 0;
    assert(runG84Post(image, sizeof(image), 0, &io, &failure));
    assert(bus.writes == 2);
    /* An invalid final script must be found before even the first MMIO write. */
    image[124] = 0x58;
    image[129] = 255;
    bus.writes = 0;
    assert(!runG84Post(image, sizeof(image), 0, &io, &failure));
    assert(bus.writes == 0 && failure == 124);
    image[124] = 0x71;
    image[112] = 0x6b;
    image[113] = 2;
    assert(!runG84Post(image, sizeof(image), 0, &io, &failure));
    assert(bus.writes == 0 && failure == 112);

    if (argc == 2) {
        static uint8_t rom[G84_PROM_SIZE];
        FILE* file = fopen(argv[1], "rb");
        assert(file);
        unsigned size = fread(rom, 1, sizeof(rom), file);
        assert(size && !ferror(file) && fgetc(file) == EOF);
        fclose(file);
        for (unsigned strap = 0; strap < 16; ++strap) {
            memset(&bus, 0, sizeof(bus));
            writeReg(&bus, 0x101000, strap << 2);
            if (!runG84Post(rom, size, strap, &io, &failure)) {
                fprintf(stderr, "strap %u: failed at %#x\n", strap, failure);
                return 1;
            }
            printf("strap %u: %u MMIO writes, %u clocks, %u GPIO resets; 0x1008a0 = %08x\n", strap, bus.writes - 1,
                bus.clocks, bus.resets, readReg(&bus, 0x1008a0));
        }
    }
    return 0;
}
