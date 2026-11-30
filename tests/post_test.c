/* SPDX-License-Identifier: MPL-2.0 */
#include "post.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct Bus {
    struct {
        uint32_t reg, value;
    } words[512];
    unsigned count, writes;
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

static void delay(void* context, unsigned us)
{
    (void)context;
    (void)us;
}

static void testBootClock(const struct G84PostIo* io, struct Bus* bus)
{
    uint8_t image[256] = {0};
    const uint8_t bit[] = {0xff, 0xb8, 'B', 'I', 'T', 0, 0, 1, 12, 6, 3, 0};
    const uint8_t tokens[] = {'I', 1, 2, 0, 32, 0, 'M', 1, 5, 0, 40, 0, 'C', 1, 10, 0, 48, 0};
    const uint8_t write[] = {0x7a, 8, 0x40, 0, 0, 0xfe, 0xff, 0xff, 0xff};
    const uint8_t pll[] = {0x4a, 0xd4, 3, 0x88, 1, 0, 2, 8, 0x40, 0, 0};
    const uint8_t frequencies[] = {0x60, 0xae, 0x0a, 0, 0xd0, 0xdd, 0x06, 0};
    const uint8_t header[] = {0x21, 4, 35, 1};
    const uint8_t vco[] = {8, 0x40, 0, 0, 0x26, 2, 0x4c, 4};
    const uint8_t inputs[] = {14, 0, 0, 0, 75, 0, 0, 0};
    const uint8_t divisors[] = {8, 255, 1, 255, 1, 1, 1, 1, 0, 7, 3};
    const uint8_t reference[] = {0xe0, 0xa5, 1, 0};

    memcpy(image, bit, sizeof(bit));
    memcpy(image + 12, tokens, sizeof(tokens));
    image[32] = 64;
    image[42] = 1;
    image[56] = 160;
    image[64] = 80;
    memcpy(image + 80, write, sizeof(write));
    memcpy(image + 89, pll, sizeof(pll));
    memcpy(image + 100, frequencies, sizeof(frequencies));
    image[108] = 0x71;

    memcpy(image + 160, header, sizeof(header));
    memcpy(image + 164, vco, sizeof(vco));
    memcpy(image + 176, inputs, sizeof(inputs));
    memcpy(image + 184, divisors, sizeof(divisors));
    memcpy(image + 195, reference, sizeof(reference));
    for (unsigned i = 0; i < 11; ++i) {
        image[11] -= image[i];
    }
    unsigned failure;
    assert(runG84Post(image, sizeof(image), 0, io, &failure));
    assert(readReg(bus, 0x4008) == 0xfe18fffe && readReg(bus, 0x400c) == 0x0d02);
    bus->cr[0x88] = 1;
    assert(runG84Post(image, sizeof(image), 0, io, &failure));
    assert(readReg(bus, 0x4008) == 0xfe59fffe && readReg(bus, 0x400c) == 0x1903);

    // Reject an invalid alternate frequency before touching any register.
    bus->cr[0x88] = 0;
    image[107] = 255;
    bus->writes = 0;
    assert(!runG84Post(image, sizeof(image), 0, io, &failure));
    assert(failure == 89 && bus->writes == 0);
}

static void testGpio(uint8_t* image, unsigned size, const struct G84PostIo* io, struct Bus* bus)
{
    // Two active lines use different register banks. The middle entry is unused.
    const uint8_t table[] = {0x40, 4, 3, 4, 7, 1, 0, 0x1c, 8, 0xff, 0, 0, 31, 2, 0, 0x63};
    image[0x36] = 144;
    image[144] = 0x40;
    image[145] = 12;
    image[150] = 0xcb;
    image[151] = 0xbd;
    image[152] = 0xdc;
    image[153] = 0x4e;
    image[154] = 164;
    memcpy(image + 164, table, sizeof(table));
    image[80] = 0x8e;
    image[81] = 0x71;
    image[46] = 0;

    writeReg(bus, 0xe104, UINT32_MAX);
    writeReg(bus, 0xe28c, UINT32_MAX);
    bus->writes = 0;
    unsigned failure;
    assert(runG84Post(image, size, 0, io, &failure));
    assert(bus->writes == 4);
    assert(readReg(bus, 0xe104) == 0xdfffffff && readReg(bus, 0xe100) == 0x00800000);
    assert(readReg(bus, 0xe284) == 0x10000000 && readReg(bus, 0xe28c) == 0x7fffffff);

    bus->writes = 0;
    image[166] = 250;
    assert(!runG84Post(image, size, 0, io, &failure));
    assert(failure == 80 && !bus->writes);
}

int main(int argc, char** argv)
{
    struct Bus bus = {0};
    struct G84PostIo io = {&bus, readReg, writeReg, readIndex, writeIndex, maskPort, delay};
    unsigned failure = 0;
    /* BIT I/M directory, script table, MMIO condition, main, subroutine and final script. */
    uint8_t image[192] = {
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

    testGpio(image, sizeof(image), &io, &bus);
    testBootClock(&io, &bus);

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
            printf("strap %u: %u MMIO writes; 0x1008a0 = %08x\n", strap, bus.writes - 1, readReg(&bus, 0x1008a0));
        }
    }
    return 0;
}
