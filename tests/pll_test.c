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
    return 0;
}
