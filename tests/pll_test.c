/* SPDX-License-Identifier: MPL-2.0 */
#include "g84.h"
#include <assert.h>
#include <string.h>

static void put32(uint8_t* p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) {
        p[i] = value >> (8 * i);
    }
}

int main(void)
{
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
