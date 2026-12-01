/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_vram.h"
#include <assert.h>
#include <string.h>

#define MIB UINT64_C(0x100000)
#define APERTURE 0x200000

struct Chip {
    uint32_t boot0;
    uint32_t fbps, ltcs, fbpas;
    uint32_t disabled_fbps, disabled_fbpas, disabled_ltcs[32];
    uint32_t size_mib[32];
    uint32_t reads, fbp_reads, fbpa_reads;
};

static uint32_t read32(void* context, uint32_t offset)
{
    struct Chip* chip = context;
    chip->reads++;

    switch (offset) {
        case 0:
            return chip->boot0;
        case 0x22438:
            return chip->fbps;
        case 0x22450:
            return chip->ltcs;
        case 0x22458:
            return chip->fbpas;
        case 0x21d38:
            return chip->disabled_fbps;
        case 0x21c14:
            return chip->disabled_fbpas;
    }

    if (offset >= 0x21d70 && offset < 0x21d70 + chip->fbps * 4) {
        unsigned fbp = (offset - 0x21d70) / 4;
        assert(!(offset & 3));
        assert(!(chip->disabled_fbps & (UINT32_C(1) << fbp)));
        chip->fbp_reads |= UINT32_C(1) << fbp;
        return chip->disabled_ltcs[fbp];
    }

    assert(offset >= 0x11020c && (offset & 0xfff) == 0x20c);
    unsigned fbpa = (offset - 0x11020c) / 0x1000;
    assert(fbpa < chip->fbps * chip->fbpas);
    assert(!(chip->disabled_fbps & (UINT32_C(1) << (fbpa / chip->fbpas))));
    assert(!(chip->disabled_fbpas & (UINT32_C(1) << fbpa)));
    chip->fbpa_reads |= UINT32_C(1) << fbpa;
    return chip->size_mib[fbpa];
}

static void testRanges(void)
{
    struct Chip chip = {.boot0 = 0x126000a1, .fbps = 3, .ltcs = 2, .fbpas = 2, .disabled_fbps = 2,
        .size_mib = {512, 512, 0, 0, 512, 512}};
    struct NvidiaRegisters registers = {&chip, APERTURE, read32};
    struct Gm206Vram out;

    assert(readGm206Vram(&registers, &out));
    assert(chip.fbp_reads == 5 && chip.fbpa_reads == 0x33);
    assert(out.partition_count == 3 && out.partitions[0].size_mib == 1024 && out.partitions[0].ltc_count == 2);
    assert(!out.partitions[1].size_mib && !out.partitions[1].ltc_count);
    assert(out.partitions[2].size_mib == 1024 && out.partitions[2].ltc_count == 2);
    assert(out.total == 2048 * MIB);
    assert(out.normal.start == MIB / 4 && out.normal.size == 2048 * MIB - MIB - MIB / 4);
    assert(!out.mixed.start && !out.mixed.size);

    chip.disabled_fbpas = 0x20;
    chip.fbpa_reads = 0;
    assert(readGm206Vram(&registers, &out));
    assert(chip.fbpa_reads == 0x13 && out.partitions[2].size_mib == 512 && out.total == 1536 * MIB);
    assert(out.normal.start + out.normal.size == 1024 * MIB);
    assert(out.mixed.start == UINT64_C(0x1000000000) + 256 * MIB && out.mixed.size == 511 * MIB);

    chip.disabled_ltcs[2] = 2;
    assert(readGm206Vram(&registers, &out));
    assert(out.partitions[2].ltc_count == 1 && out.normal.start + out.normal.size == 1535 * MIB);
    assert(!out.mixed.size);
}

static void testRejection(void)
{
    struct Chip chip = {.boot0 = 0x840000a1, .fbps = 1, .ltcs = 1, .fbpas = 1, .size_mib = {512}};
    struct NvidiaRegisters registers = {&chip, APERTURE, read32};
    struct Gm206Vram out;
    unsigned char saved[sizeof(out)];
    memset(&out, 0xcc, sizeof(out));
    memcpy(saved, &out, sizeof(out));

    assert(!readGm206Vram(&registers, &out) && chip.reads == 1);
    chip.boot0 = 0x126000a1;
    registers.size = 0x11020f;
    assert(!readGm206Vram(&registers, &out) && !chip.fbpa_reads);
    registers.size = APERTURE;
    chip.fbpas = 33;
    assert(!readGm206Vram(&registers, &out) && !chip.fbpa_reads);
    chip.fbpas = 1;
    chip.disabled_ltcs[0] = 1;
    assert(!readGm206Vram(&registers, &out));
    chip.disabled_ltcs[0] = 0;
    chip.size_mib[0] = UINT32_MAX;
    assert(!readGm206Vram(&registers, &out));
    chip.size_mib[0] = 0;
    assert(!readGm206Vram(&registers, &out));
    chip.size_mib[0] = 1;
    assert(!readGm206Vram(&registers, &out));
    assert(memcmp(saved, &out, sizeof(out)) == 0);
}

static void testTopMask(void)
{
    struct Chip chip = {.boot0 = 0x126000a1, .fbps = 32, .ltcs = 32, .fbpas = 1,
        .disabled_fbps = 0x7fffffff};
    chip.size_mib[31] = 128;
    chip.disabled_ltcs[31] = 0x7fffffff;
    struct NvidiaRegisters registers = {&chip, APERTURE, read32};
    struct Gm206Vram out;
    assert(readGm206Vram(&registers, &out));
    assert(out.total == 128 * MIB && out.partitions[31].ltc_count == 1);
    assert(chip.fbp_reads == UINT32_C(0x80000000) && chip.fbp_reads == chip.fbpa_reads);
}

int main(void)
{
    testRanges();
    testRejection();
    testTopMask();
    return 0;
}
