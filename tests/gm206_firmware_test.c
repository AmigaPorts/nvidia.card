/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include <string.h>
#include "gm206_firmware.h"

static void put32(uint8_t* p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) {
        p[i] = value >> (i * 8);
    }
}

static void part(uint8_t* p, unsigned blocks, uint8_t type, bool last)
{
    p[0] = 0x55;
    p[1] = 0xaa;
    p[0x18] = 0x20;
    memcpy(p + 0x20, "PCIR", 4);
    p[0x2a] = 0x18;
    p[0x30] = blocks;
    p[0x34] = type;
    p[0x35] = last ? 0x80 : 0;
}

static void descriptor(uint8_t* p)
{
    put32(p, 0x80);
    put32(p + 4, 0x80);
    put32(p + 8, 0x180);
    put32(p + 12, 0x400);
    put32(p + 16, 0x100);
    put32(p + 20, 0x60);
    put32(p + 24, 0x80);
    put32(p + 28, 0xc0);
    put32(p + 32, 0x20);
    put32(p + 36, 0x60);
    put32(p + 40, 0x800);
    put32(p + 44, 0x20);
}

static void makeRom(uint8_t* rom)
{
    part(rom, 1, 0, false);
    part(rom + 512, 1, 3, true);
    // NPDE continues the image chain beyond the last ordinary PCI image.
    memcpy(rom + 512 + 0x40, "NPDE", 4);
    rom[512 + 0x48] = 1;
    part(rom + 1024, 2, 0xe0, true);

    uint8_t* bit = rom + 0x60;
    const uint8_t header[] = {0xff, 0xb8, 'B', 'I', 'T', 0, 0, 1, 12, 6, 2, 0};
    memcpy(bit, header, sizeof(header));
    for (unsigned i = 0; i < sizeof(header) - 1; ++i) {
        bit[11] -= bit[i];
    }
    const uint8_t entries[] = {'p', 2, 4, 0, 0xa0, 0, 'I', 1, 0x1c, 0, 0xa4, 0};
    memcpy(bit + 12, entries, sizeof(entries));
    put32(rom + 0xa0, 0x240);
    put32(rom + 0xa4 + 0x14, 0x00080180);
    put32(rom + 0xa4 + 0x18, 0x00100190);

    uint8_t* table = rom + 1024 + 0x40;
    const uint8_t records[] = {1, 6, 6, 2, 1, 0x30, 4, 1, 0x80, 2, 0, 0, 1, 1, 0x60, 3, 0, 0};
    memcpy(table, records, sizeof(records));
    descriptor(rom + 1024 + 0x80);
    descriptor(rom + 1024 + 0x160);
}

static void rejected(const uint8_t* rom, unsigned size)
{
    struct Gm206Firmware output;
    memset(&output, 0xa5, sizeof(output));
    struct Gm206Firmware before;
    memcpy(&before, &output, sizeof(output));
    assert(!readGm206Firmware(rom, size, &output));
    assert(!memcmp(&before, &output, sizeof(output)));
}

int main(void)
{
    uint8_t rom[2048] = {0};
    makeRom(rom);
    struct Gm206DisplayDirectory directory = {0};
    assert(!readGm206DisplayDirectory(rom, sizeof(rom), &directory));
    uint8_t* token = rom + 0x60 + 12;
    struct Gm206GrConfig config;
    assert(readGm206GrConfig(rom, sizeof(rom), &config) && !config.controls);
    token[0] = 'P';
    token[2] = 0x64;
    put32(rom + 0x100, 0x248);
    put32(rom + 0x448, 0x03020410);
    assert(readGm206GrConfig(rom, sizeof(rom), &config));
    assert(config.offset == 0x44c && config.controls == 2 && config.values == 3);
    put32(rom + 0x100, 0x5fe);
    assert(!readGm206GrConfig(rom, sizeof(rom), &config));
    put32(rom + 0x100, 0x5f0);
    put32(rom + 0x7f0, 0x03020410);
    assert(!readGm206GrConfig(rom, sizeof(rom), &config));
    makeRom(rom);
    token[0] = 'U';
    token[1] = 1;
    put32(rom + 0xa0, 0x100);
    assert(readGm206DisplayDirectory(rom, 512, &directory));
    assert(directory.table == 0x100 && directory.legacy_size == 512);
    assert(!readGm206DisplayDirectory(rom, 511, &directory));
    put32(rom + 0xa0, 510);
    assert(!readGm206DisplayDirectory(rom, sizeof(rom), &directory));
    assert(directory.table == 0x100 && directory.legacy_size == 512);
    makeRom(rom);
    struct Gm206Firmware output;
    assert(readGm206Firmware(rom, sizeof(rom), &output));
    assert(output.devinit.entry == 0x180 && output.devinit.args == 0x400);
    assert(output.devinit.boot.offset == 0x4b0 && output.devinit.boot.address == 0x180 &&
        output.devinit.boot.size == 0x40);
    assert(output.devinit.code.offset == 0x4f0 && output.devinit.code.address == 0x1c0 &&
        output.devinit.code.size == 0x20);
    assert(output.devinit.data.offset == 0x510 && output.devinit.data.address == 0x800 &&
        output.devinit.data.size == 0x20);
    assert(output.has_preos && output.preos.boot.offset == 0x590);
    assert(output.tables.offset == 0x180 && output.tables.size == 8);
    assert(output.scripts.offset == 0x190 && output.scripts.size == 16);

    for (unsigned size = 0; size < sizeof(rom); ++size) {
        rejected(rom, size);
    }
    rejected(0, 0);
    assert(!readGm206Firmware(rom, sizeof(rom), 0));

    rom[0x440 + 3] = 1;
    assert(readGm206Firmware(rom, sizeof(rom), &output) && !output.has_preos);
    rom[0x440 + 3] = 2;
    rom[0x440 + 12] = 4;
    rejected(rom, sizeof(rom));
    rom[0x440 + 12] = 1;
    rom[0x440 + 6] = 0;
    rejected(rom, sizeof(rom));
    rom[0x440 + 6] = 4;
    rom[0x440 + 7] = 2;
    rejected(rom, sizeof(rom));
    rom[0x440 + 7] = 1;

    const struct { unsigned pos; uint32_t value; } invalid[] = {
        {0x60, 0}, {0x68, 0xffffffff}, {0x6d, 0}, {0xa0, 0xfffffffe},
        {0xa4 + 0x14, 0x000801ff}, {0x440, 0x02030401}, {0x440, 0x02060402},
        {0x444, 0}, {0x448, 0x5d1}, {0x480, 0x7f}, {0x484, 0x200}, {0x494, 0x20}, {0x480 + 28, 0x40},
        {0x480 + 16, 0xfffffff0},
        {0x480 + 32, 0xfffffffd}, {0x480 + 36, 0x400}, {0x480 + 40, 0xfffffff0},
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        uint8_t* target = rom + invalid[i].pos;
        uint8_t original[4];
        memcpy(original, target, sizeof(original));
        put32(target, invalid[i].value);
        rejected(rom, sizeof(rom));
        memcpy(target, original, sizeof(original));
    }

    // An EFI payload at the logical offset must never be treated as PMU data.
    rom[512 + 0x4a] = 0x80;
    memcpy(rom + 512 + 0x80, rom + 1024 + 0x80, 0xc0);
    rejected(rom, sizeof(rom));
    return 0;
}
