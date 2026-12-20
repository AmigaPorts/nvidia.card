/* SPDX-License-Identifier: MPL-2.0 */
#include "g84.h"
#include "gm206.h"
#include "gm206_clock.h"
#include <assert.h>
#include <string.h>

static void put32(uint8_t* p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) {
        p[i] = value >> (8 * i);
    }
}

static void testGm206Clock(void)
{
    uint8_t image[64] = {[4] = 0x40, 4, 11, 1, 0x81, 32, 0};
    put32(image + 11, 0x614940);
    image[17] = 27;
    uint8_t* limits = image + 32;
    put32(limits, 1200u << 16 | 600);
    put32(limits + 4, 75u << 16 | 25);
    put32(limits + 8, 0xff08ff01);
    limits[12] = 1;
    limits[13] = 63;

    struct Gm206PixelClock clock;
    assert(calculateGm206PixelClock(image, sizeof(image), 4, 1, 148500000, &clock));
    assert(clock.reg == 0x614940 && clock.hz == 148500000 && clock.m == 1 && clock.n == 43 &&
        clock.p == 8 && clock.fraction == 4096);
    assert(calculateGm206PixelClock(image, sizeof(image), 4, 1, 146250000, &clock));
    assert(clock.n == 42 && clock.p == 8 && clock.fraction == 6827 && clock.hz == 146250137);
    assert(!calculateGm206PixelClock(image, sizeof(image), 4, 1, 0, &clock));
    assert(!calculateGm206PixelClock(image, sizeof(image), 4, 0, 148500000, &clock));
    assert(!calculateGm206PixelClock(image, sizeof(image), 4, 1, 1000000, &clock));
    assert(!calculateGm206PixelClock(image, 45, 4, 1, 148500000, &clock));
    image[11] = 0;
    assert(!calculateGm206PixelClock(image, sizeof(image), 4, 1, 148500000, &clock));
    assert(clock.hz == 146250137);
}

static void testGpcLimits(void)
{
    uint8_t image[64] = {[4] = 0x40, 5, 16, 1, 0, 8, 48, 0};
    put32(image + 12, 0x137000);
    put32(image + 16, 405u << 16 | 405);
    put32(image + 48, 2800u << 16 | 1400);
    put32(image + 52, 110u << 16 | 50);
    put32(image + 56, 0xff080808);
    image[60] = 1;
    image[61] = 2;

    struct Gm206GpcLimits limits;
    assert(readGm206GpcLimits(image, sizeof(image), 4, &limits));
    assert(limits.reference_mhz == 405 && limits.min_vco_mhz == 1400 && limits.max_vco_mhz == 2800);
    assert(limits.min_input_mhz == 50 && limits.max_input_mhz == 110);
    assert(limits.min_m == 8 && limits.max_m == 8 && limits.min_n == 8 && limits.max_n == 255);
    assert(limits.min_p == 1 && limits.max_p == 2);
    assert(!readGm206GpcLimits(image, 61, 4, &limits));
    image[12] = 1;
    assert(!readGm206GpcLimits(image, sizeof(image), 4, &limits));
    image[12] = 0;
    image[7] = 2;
    memcpy(image + 25, image + 9, 16);
    assert(!readGm206GpcLimits(image, sizeof(image), 4, &limits));
}

int main(void)
{
    testGm206Clock();
    testGpcLimits();
    uint8_t image[80] = {0};
    uint8_t* table = image + 6;
    table[0] = 0x21;
    table[1] = 4;
    table[2] = 35;
    table[3] = 2;

    uint8_t* def = table + 4;
    put32(def + 4, (1100u << 16) | 550);
    put32(def + 12, 14);
    put32(def + 16, 75);
    put32(def + 20, 0xff01ff08);
    put32(def + 24, 0x01010101);
    def[29] = 7;
    put32(def + 31, 108000);

    uint8_t* mem = def + 35;
    memcpy(mem, def, 35);
    put32(mem, 0x4008);
    mem[30] = 3;
    struct G84PllProgram clock;
    assert(calculateG84BootPll(image, sizeof(image), 6, 0x4008, 700000, &clock));
    assert(clock.coefficient == 0x0d02 && clock.control == (3u << 19) && clock.mask == 0x01ff0000);
    assert(calculateG84BootPll(image, sizeof(image), 6, 0x4028, 540000, &clock));
    assert(clock.coefficient == 0x1402 && clock.control == (1u << 16) && clock.mask == 0x70000);
    assert(calculateG84BootPll(image, sizeof(image), 6, 0x4030, 450000, &clock));
    assert(clock.coefficient == 0x1903 && clock.control == (1u << 16));

    assert(!calculateG84BootPll(image, sizeof(image) - 1, 6, 0x4008, 700000, &clock));
    assert(!calculateG84BootPll(image, sizeof(image), 6, 0x4008, UINT32_MAX, &clock));
    assert(!calculateG84BootPll(image, sizeof(image), 6, 0x614100, 65000, &clock));
    mem[22] = 0;
    assert(!calculateG84BootPll(image, sizeof(image), 6, 0x4008, 700000, &clock));
    mem[22] = 1;
    mem[24] = 2;
    assert(!calculateG84BootPll(image, sizeof(image), 6, 0x4008, 700000, &clock));
    mem[24] = 1;
    put32(mem + 31, 0);
    assert(!calculateG84BootPll(image, sizeof(image), 6, 0x4008, 700000, &clock));
    put32(mem, 0x614900);
    put32(mem + 4, (300u << 16) | 150);
    put32(mem + 8, (1000u << 16) | 500);
    put32(mem + 12, (25u << 16) | 2);
    put32(mem + 16, (75u << 16) | 27);
    put32(mem + 20, 0x0202640f);
    put32(mem + 24, 0xff013208);
    mem[29] = 6;
    put32(mem + 31, 27000);

    struct G84Clock pixels[G84_PIXEL_CLOCK_COUNT];
    assert(calculateG84PixelClocks(image, sizeof(image), 6, 1, pixels) == G84_PIXEL_CLOCK_COUNT);
    assert(pixels[0].hz == 25191964 && pixels[4].hz == 64968750);
    for (unsigned i = 0; i < G84_PIXEL_CLOCK_COUNT; ++i) {
        struct G84Clock clock = pixels[i];
        uint64_t numerator = UINT64_C(27000000) * clock.na * clock.nb;
        unsigned divisor = clock.ma * clock.mb << clock.p;
        assert(clock.ma == 2 && clock.p <= 6 && clock.hz == (numerator + divisor / 2) / divisor);
        assert(i == 0 || pixels[i - 1].hz < clock.hz);
    }
    assert(!calculateG84PixelClocks(image, sizeof(image) - 1, 6, 1, pixels));
    assert(!calculateG84PixelClocks(image, sizeof(image), 6, 2, pixels));
    mem[26] = 0;
    assert(!calculateG84PixelClocks(image, sizeof(image), 6, 1, pixels));
    return 0;
}
