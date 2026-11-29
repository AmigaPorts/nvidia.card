/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include <string.h>
#include "g84.h"

static uint8_t rom[65536];
static uint32_t boot = 0x084000a2;
static uint32_t shadow = 9;
static uint32_t amount = 0x10000000;
static uint32_t selector = 0x51;
static unsigned writes;
static bool deny_selector;

static void writeRegister(void* context, uint32_t reg, uint32_t value)
{
    (void)context;
    assert(reg == 0x088050 && (value & ~1u) == 0x50);
    if (!deny_selector) {
        selector = value;
    }
    ++writes;
}

static uint32_t load(void* context, uint32_t offset)
{
    (void)context;
    assert(!(offset & 3));
    if (offset == 0) {
        return boot;
    }
    if (offset == 0x10020c) {
        return amount;
    }
    if (offset == 0x1700) {
        return 0x0ff0;
    }
    if (offset == 0x619f04) {
        return shadow;
    }
    if (offset == 0x088050) {
        return selector;
    }
    if (offset >= 0x300000 && offset <= 0x30fffc) {
        assert(!(selector & 1));
        offset = 0x7f0000 + (offset - 0x300000);
    }
    assert(offset >= 0x7f0000 && offset <= 0x7ffffc);
    unsigned i = offset - 0x7f0000;
    return rom[i] | (unsigned)rom[i + 1] << 8 | (unsigned)rom[i + 2] << 16 | (unsigned)rom[i + 3] << 24;
}

int main(void)
{
    struct NvidiaRegisters registers = {NULL, 0x1000000, load};
    struct G84Firmware firmware = {0};
    const uint8_t dcb[] = {
        0x40, 10, 2, 12, 0x00, 0x02, 0xcb, 0xbd, 0xdc, 0x4e, 0x12, 3, 0, 2, 0x20, 0, 0, 0, 0, 0, 0, 0, 0x0e};
    const uint8_t i2c[] = {0x40, 4, 2, 4, 0, 0, 0, 0, 4, 0, 0, 5};

    rom[0] = 0x55;
    rom[1] = 0xaa;
    rom[0x37] = 1;
    memcpy(rom + 0x100, dcb, sizeof(dcb));
    memcpy(rom + 0x200, i2c, sizeof(i2c));
    assert(readG84Firmware(&registers, &firmware, NULL));
    assert(firmware.count == 1 && firmware.vram == 0x10000000);
    assert(firmware.outputs[0].sor == 1 && firmware.outputs[0].link == 2);
    assert(firmware.outputs[0].ddc == 4 && firmware.outputs[0].heads == 3);
    shadow = 0x0fff09;
    assert(readG84Firmware(&registers, &firmware, NULL));
    shadow = 0x200009;
    assert(!readG84Firmware(&registers, &firmware, NULL));
    shadow = 0;
    assert(!readG84Firmware(&registers, &firmware, NULL));
    amount = 0;
    rom[2] = 128;
    assert(readG84Firmware(&registers, &firmware, writeRegister));
    assert(firmware.vram == 0 && firmware.count == 1 && selector == 0x51 && writes == 2);
    rom[2] = 1;
    assert(!readG84Firmware(&registers, &firmware, writeRegister));
    assert(selector == 0x51 && writes == 4);
    deny_selector = true;
    assert(!readG84Firmware(&registers, &firmware, writeRegister));
    assert(selector == 0x51 && writes == 6);
    deny_selector = false;
    selector = 0x50;
    rom[2] = 128;
    assert(readG84Firmware(&registers, &firmware, writeRegister));
    assert(writes == 6);
    amount = 0x10000000;
    shadow = 9;
    rom[0x103] = 3;
    assert(!readG84Firmware(&registers, &firmware, NULL));
    rom[0x103] = 12;
    rom[0x10c] = 0x10;
    assert(readG84Firmware(&registers, &firmware, NULL) && firmware.count == 0);
    rom[0x36] = rom[0x37] = 255;
    assert(!readG84Firmware(&registers, &firmware, NULL));
    static uint8_t image[1024];
    memset(rom, 0, sizeof(rom));
    rom[0] = 0x55;
    rom[1] = 0xaa;
    rom[2] = 1;
    rom[0x18] = 0x40;
    memcpy(rom + 0x40, "PCIR", 4);
    rom[0x44] = 0xde;
    rom[0x45] = 0x10;
    rom[0x4a] = 0x18;
    rom[0x50] = 2;
    for (unsigned i = 0; i < 511; ++i) {
        rom[511] -= rom[i];
    }
    rom[600] = 0xfd;
    assert(copyG84Prom(&registers, NULL, image, sizeof(image)) == 1024);
    assert(!memcmp(image, rom, sizeof(image)));
    selector |= 1;
    assert(!copyG84Prom(&registers, NULL, image, sizeof(image)));
    assert(copyG84Prom(&registers, writeRegister, image, sizeof(image)) == 1024 && selector == 0x51);
    assert(!copyG84Prom(&registers, writeRegister, image, sizeof(image) - 1) && selector == 0x51);
    rom[511] ^= 1;
    assert(!copyG84Prom(&registers, writeRegister, image, sizeof(image)) && selector == 0x51);
    rom[0x19] = 0xff;
    assert(!copyG84Prom(&registers, writeRegister, image, sizeof(image)) && selector == 0x51);
    boot = 0x12600000;
    assert(!readG84Firmware(&registers, &firmware, NULL));
}
