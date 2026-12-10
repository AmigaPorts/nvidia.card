/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_grctx.h"
#include "gm206_fifo.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    BASE = 0x10000,
    MEM_BYTES = 0x500000,
    REG_BYTES = 0x510000,
    GR_PAGES = 4 + GM206_GR_PUSH_PAGES,
    UPLOAD_PAGES = 4 + GM206_CE_PUSH_PAGES + GM206_UPLOAD_SLOTS,
};
static uint32_t memory[MEM_BYTES / 4], registers[REG_BYTES / 4];
static uint32_t expected_instance, image_offset;
static unsigned writes, saves;
static bool fail_save;

static uint32_t get(void* context, uint32_t offset)
{
    assert(!(offset & 3) && offset < (context == registers ? REG_BYTES : MEM_BYTES));
    uint32_t* words = context;
    return words[offset / 4];
}

static void put(void* context, uint32_t offset, uint32_t value)
{
    assert(!(offset & 3) && offset < (context == registers ? REG_BYTES : MEM_BYTES));
    ++writes;
    if (context == registers) {
        if (offset == 0x404170) {
            value &= ~0x10u;
        }
        if (offset == 0x409504) {
            assert(registers[0x409500 / 4] == ((expected_instance >> 12) | 0x80000000));
            if (value == 3) {
                assert(memory[(BASE + 0x210) / 4] == 0x80004 && memory[(BASE + 0x214) / 4] == 1);
                registers[0x409800 / 4] = 0x10;
                registers[0x409b00 / 4] = 0x80000000;
            } else {
                assert(value == 9);
                registers[0x409800 / 4] = fail_save ? 2 : 1;
                if (!fail_save) {
                    memory[(image_offset + 0x100) / 4] = 0x98765123;
                    ++saves;
                }
            }
        }
    }
    ((uint32_t*)context)[offset / 4] = value;
}

static void delay(void* context, unsigned us)
{
    (void)context;
    assert(us == 10 || us == 100);
}

static struct Gm206Blob file(const char* root, const char* name)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", root, name);
    FILE* f = fopen(path, "rb");
    assert(f && !fseek(f, 0, SEEK_END));
    long length = ftell(f);
    assert(length > 0 && !fseek(f, 0, SEEK_SET));
    uint8_t* bytes = malloc(length);
    assert(bytes && fread(bytes, 1, length, f) == (size_t)length);
    fclose(f);
    return (struct Gm206Blob){bytes, (uint32_t)length};
}

int main(int argc, char** argv)
{
    struct Gm206Gr gr = {.powered = true, .gpcs = 2, .tpcs = {4,4}, .total_tpcs = 8,
        .row_offset = 1, .tiles = {0,1,1,0,0,1,1,0}, .context_bytes = 0x2b500};
    const uint8_t ctx_data[12] = {4,2,0x40};
    const uint8_t bundle[8] = {0,0xe1,0,0,7};
    const uint8_t method[16] = {0x97,0xb1,0,1,1,0,0,0, 0x97,0xb1,0x47,6,1,9,0,0};
    struct Gm206Blob files[GM206_GR_FILE_COUNT] = {
        [GM206_GR_CTX] = {ctx_data, sizeof(ctx_data)},
        [GM206_GR_BUNDLE] = {bundle, sizeof(bundle)},
        [GM206_GR_METHOD] = {method, sizeof(method)}
    };
    if (argc == 2) {
        files[GM206_GR_CTX] = file(argv[1], "sw_ctx.bin");
        files[GM206_GR_BUNDLE] = file(argv[1], "sw_bundle_init.bin");
        files[GM206_GR_METHOD] = file(argv[1], "sw_method_init.bin");
    }
    struct Gm206HdmiIo io = {{registers, REG_BYTES, get}, put, NULL, delay};
    struct Gm206Memory mem = {{memory, MEM_BYTES, get}, put};
    registers[0x100c80 / 4] = 0x208001;
    registers[0x500c30 / 4] = registers[0x508c30 / 4] = 3;
    registers[0x500c34 / 4] = registers[0x508c34 / 4] = 12;
    expected_instance = BASE;
    image_offset = BASE + (1 + GR_PAGES + UPLOAD_PAGES) * 4096 + 0x40000 + 0x80000;
    uint32_t bytes = sizeGm206GrContext(&gr, 16, (struct Gm206VramRange){0});
    struct Gm206VramRange range = {BASE, bytes};
    struct Gm206GrContext ctx = {0};

    memset(memory, 0xab, sizeof(memory));
    assert(!buildGm206GrContext(&ctx, &gr, &io, &mem, (struct Gm206VramRange){BASE, bytes - 1}, (struct Gm206VramRange){0}, files));
    assert(!writes);
    assert(buildGm206GrContext(&ctx, &gr, &io, &mem, range, (struct Gm206VramRange){0}, files));
    assert(ctx.legacy_front_face == (argc == 2 ? 0x900 : 0x901));
    uint32_t queue_pde = ctx.tables + (ctx.entries_va >> 26) * 8;
    uint32_t queue_table = (memory[queue_pde / 4 + 1] & ~1u) << 8;
    unsigned first_queue_page = (ctx.entries_va >> 12) & 16383;
    // The GPFIFO entries, both command pages and the semaphore have disjoint
    // contiguous mappings. The first page beyond the queue is inaccessible.
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t physical = ctx.queue + (2 + i) * 4096;
        assert(memory[queue_table / 4 + 2 * (first_queue_page + i)] == ((physical >> 8) | 1));
    }
    assert(!memory[queue_table / 4 + 2 * (first_queue_page + GR_PAGES - 2)]);
    assert(ctx.upload_queue == BASE + (1 + GR_PAGES) * 4096);
    assert(ctx.upload_entries_va == ctx.entries_va + (GR_PAGES - 2) * 4096 + GM206_ASYNC_SLOTS * GM206_WIDE_SLOT_BYTES);
    unsigned upload_page = (ctx.upload_entries_va >> 12) & 16383;
    assert(!memory[queue_table / 4 + 2 * (upload_page - 1)]);
    for (unsigned page = 0; page < UPLOAD_PAGES - 2; ++page) {
        uint32_t physical = ctx.upload_queue + (2 + page) * 4096;
        assert(memory[queue_table / 4 + 2 * (upload_page + page)] == ((physical >> 8) | 1));
    }
    assert(!memory[queue_table / 4 + 2 * (upload_page + UPLOAD_PAGES - 2)]);
    assert(saves == 1 && ctx.ready && !ctx.bound && ctx.patch_count == 36);
    assert(memory[(ctx.image + 0x100) / 4] == 0x98765123 && memory[(ctx.image + 0x10) / 4] == 36);
    assert(memory[(BASE - 4) / 4] == 0xabababab && memory[(BASE + bytes) / 4] == 0xabababab);
    assert(registers[0x405b60 / 4] == 0x11011000 && registers[0x405ba0 / 4] == 0x06040200);
    assert(memory[(BASE + 0x210) / 4] == 0 && memory[(BASE + 0x214) / 4] == 0);
    assert(registers[0x405870 / 4] == 0x44 && registers[0x4041c4 / 4] == 255);
    assert(memory[ctx.patches / 4] == 0x40800c && memory[(ctx.image + 0x18) / 4] == 1);

    ctx = (struct Gm206GrContext){0};
    struct Gm206VramRange pixels = {4096, BASE - 4096};
    struct Gm206VramRange combined = {BASE, sizeGm206GrContext(&gr, 16, pixels)};
    assert(combined.size == bytes + 5 * 0x20000);
    image_offset += combined.size - bytes;
    assert(buildGm206GrContext(&ctx, &gr, &io, &mem, combined, pixels, files));
    uint32_t first_table = (memory[(ctx.tables + 4) / 4] & ~1u) << 8;
    assert(memory[first_table / 4] == 0);
    for (unsigned page = 1; page < BASE / 4096; ++page) {
        assert(memory[(first_table + page * 8) / 4] == (page << 4 | 1));
    }
    assert(memory[(first_table + BASE / 4096 * 8) / 4] == 0);

    // All five views cover exactly the same P96 pages. Their storage
    // kind changes the layout interpreted by the GPU memory controller.
    const uint64_t aliases[] = {GM206_COLOR_VA, GM206_Z16_VA, GM206_ZF32_VA, GM206_Z24S8_VA};
    const uint32_t kinds[] = {0xfe, 0x01, 0x7b, 0x46};
    for (unsigned i = 0; i < sizeof(aliases) / sizeof(*aliases); ++i) {
        uint32_t pde = ctx.tables + (aliases[i] >> 26) * 8;
        uint32_t table = (memory[pde / 4 + 1] & ~1u) << 8;
        assert(table && memory[table / 4] == 0);
        for (unsigned page = 1; page < BASE / 4096; ++page) {
            assert(memory[table / 4 + 2 * page] == (page << 4 | 1));
            assert(memory[table / 4 + 2 * page + 1] == (kinds[i] << 4));
        }
        assert(memory[table / 4 + 2 * (BASE / 4096)] == 0);
    }


    ctx = (struct Gm206GrContext){0};
    image_offset -= combined.size - bytes;
    fail_save = true;
    assert(!buildGm206GrContext(&ctx, &gr, &io, &mem, range, (struct Gm206VramRange){0}, files));
    assert(ctx.bound && !ctx.ready && memory[(BASE + 0x214) / 4] == 1);
    if (argc == 2) {
        free((void*)files[GM206_GR_CTX].bytes);
        free((void*)files[GM206_GR_BUNDLE].bytes);
        free((void*)files[GM206_GR_METHOD].bytes);
    }
    puts("GM206 graphics context geometry, protected buffers, FECS bind/save, image header and failure retention passed.");
}
