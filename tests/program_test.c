/* SPDX-License-Identifier: MPL-2.0 */
#include <nvidia/program.h>

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "uniform_layout.h"

enum { STAGES = 40, SYMBOLS = 88, STRINGS = 144, VS = 152, FS = 248, SIZE = 344 };

static void word(uint8_t* file, unsigned offset, uint32_t value)
{
    file[offset] = value >> 24;
    file[offset + 1] = value >> 16;
    file[offset + 2] = value >> 8;
    file[offset + 3] = value;
}

static void rejectedWord(uint8_t* file, unsigned offset, uint32_t value)
{
    uint8_t original[4];
    memcpy(original, file + offset, sizeof(original));
    word(file, offset, value);

    struct NvidiaProgram program = {.symbol_count = 73};
    assert(!readNvidiaProgram(file, SIZE, &program));
    assert(program.symbol_count == 73);
    memcpy(file + offset, original, sizeof(original));
}

static void checkCompilerOutput(const char* path)
{
    FILE* stream = fopen(path, "rb");
    assert(stream && fseek(stream, 0, SEEK_END) == 0);
    long size = ftell(stream);
    assert(size > 0 && fseek(stream, 0, SEEK_SET) == 0);

    uint8_t* bytes = malloc((size_t)size);
    assert(bytes && fread(bytes, 1, (size_t)size, stream) == (size_t)size);
    fclose(stream);

    struct NvidiaProgram program;
    assert(readNvidiaProgram(bytes, (size_t)size, &program));
    printf("%s: VS %lu bytes, FS %lu bytes, %lu symbols\n", path,
        (unsigned long)program.vertex.size, (unsigned long)program.fragment.size,
        (unsigned long)program.symbol_count);
    for (uint32_t i = 0; i < program.symbol_count; ++i) {
        struct NvidiaProgramSymbol symbol;
        assert(getNvidiaProgramSymbol(&program, i, &symbol));
        printf("  %s location %lu\n", symbol.name, (unsigned long)symbol.location);
    }
    free(bytes);
}

int main(int argc, char** argv)
{
    uint8_t storage[SIZE + 1] = {0};
    uint8_t* file = storage + 1; /* A HUNK need not align a file buffer. */
    const uint32_t metadata[] = {
        0x4e564750, 1, SIZE, 0x126, 2, STAGES, 2, SYMBOLS, STRINGS, 8,
        1, VS, 96, 4, 192, 0,
        5, FS, 96, 5, 192, 0,
        NVIDIA_ATTRIBUTE, 0, 0x8b52, 1, 7, 0, UINT32_MAX,
        NVIDIA_UNIFORM, 4, 0x8b5b, 3, 7, 16, 48
    };
    for (unsigned i = 0; i < sizeof(metadata) / sizeof(metadata[0]); ++i) {
        word(file, 4 * i, metadata[i]);
    }
    memcpy(file + STRINGS, "pos\0mat", 8);
    file[VS] = 0x61;
    file[VS + 1] = 4;
    file[FS] = 0x62;
    file[FS + 1] = 20;

    struct NvidiaProgram program;
    struct NvidiaProgramSymbol symbol;
    assert(readNvidiaProgram(file, SIZE, &program));
    assert(program.vertex.image == file + VS && program.fragment.image == file + FS);
    assert(program.fragment.registers == 5 && program.vertex.uniform_bytes == 192);
    assert(getNvidiaProgramSymbol(&program, 0, &symbol) && !strcmp(symbol.name, "pos"));
    assert(symbol.vertex == 0 && symbol.fragment == UINT32_MAX && symbol.location == 7);
    assert(getNvidiaProgramSymbol(&program, 1, &symbol) && !strcmp(symbol.name, "mat"));
    assert(symbol.type == 0x8b5b && symbol.array_size == 3 && symbol.location == 7);
    assert(!getNvidiaProgramSymbol(&program, 2, &symbol));

    for (unsigned i = 0; i < SIZE; ++i) {
        assert(!readNvidiaProgram(file, i, &program));
    }
    rejectedWord(file, 0, 0x5047564e);
    rejectedWord(file, 4, 2);
    rejectedWord(file, 12, 0x84);
    rejectedWord(file, 16, 1);
    rejectedWord(file, 20, STAGES - 1);
    rejectedWord(file, 24, UINT32_MAX);
    rejectedWord(file, 28, UINT32_MAX - 3);
    rejectedWord(file, 32, VS);
    rejectedWord(file, STAGES, 4);
    rejectedWord(file, STAGES + 4, FS);
    rejectedWord(file, STAGES + 8, 80);
    rejectedWord(file, STAGES + 8, 120); /* trailing schedule without an instruction */
    rejectedWord(file, STAGES + 12, 256);
    rejectedWord(file, STAGES + 16, 193);
    rejectedWord(file, STAGES + 20, 1);
    rejectedWord(file, STAGES + 24, 1);
    rejectedWord(file, VS, 0x00000461);
    rejectedWord(file, FS, 0x61040000);
    rejectedWord(file, SYMBOLS, 9);
    rejectedWord(file, SYMBOLS + 4, 8);
    rejectedWord(file, SYMBOLS + 4, 3);
    rejectedWord(file, SYMBOLS + 8, 0xdead);
    rejectedWord(file, SYMBOLS + 12, UINT32_MAX);
    rejectedWord(file, SYMBOLS + 16, 16);
    rejectedWord(file, SYMBOLS + 20, 16);
    rejectedWord(file, SYMBOLS + 24, 0);
    rejectedWord(file, SYMBOLS + 28 + 12, 4);
    rejectedWord(file, SYMBOLS + 28 + 20, 1);
    rejectedWord(file, STRINGS + 4, 0x6d617478);

    /* Two array elements may fill the last handles in one stage and use
     * different handles in the other, independently of numeric uniforms. */
    unsigned sampler = SYMBOLS + 28;
    word(file, sampler, NVIDIA_SAMPLER);
    word(file, sampler + 8, 0x8b5e);
    word(file, sampler + 12, 2);
    word(file, sampler + 20, 14);
    word(file, sampler + 24, 0);
    assert(readNvidiaProgram(file, SIZE, &program));
    word(file, sampler + 8, 0x8b60);
    assert(readNvidiaProgram(file, SIZE, &program));
    uint32_t first;
    uint32_t count = measureUniformMap(&program, &first);
    assert(count == 2);
    struct Gm206UniformMap* map = calloc(1, sizeof(*map) + count * sizeof(*map->entries));
    assert(map);
    map->first = first;
    map->count = count;
    populateUniformMap(&program, map);
    struct Gm206UniformLayout fallback;
    const struct Gm206UniformLayout* layout = lookupUniformLayout(&program, map, first, &fallback);
    assert(layout && layout->sampler && uniformUploadFits(layout, 2, 8));
    layout = lookupUniformLayout(&program, NULL, first + 1, &fallback);
    assert(layout && layout->sampler && layout->offset[0] == 15 && layout->offset[1] == 1);
    free(map);

    rejectedWord(file, sampler + 8, 0x8b52);
    rejectedWord(file, sampler + 12, 0);
    rejectedWord(file, sampler + 12, 17);
    rejectedWord(file, sampler + 20, 15);
    rejectedWord(file, sampler + 24, 15);
    word(file, sampler + 20, UINT32_MAX);
    assert(readNvidiaProgram(file, SIZE, &program));
    rejectedWord(file, sampler + 24, UINT32_MAX);
    word(file, SYMBOLS, NVIDIA_SAMPLER);
    word(file, SYMBOLS + 8, 0x8b5e);
    word(file, SYMBOLS + 16, 0);
    assert(readNvidiaProgram(file, SIZE, &program));
    rejectedWord(file, SYMBOLS + 24, 1);

    for (int i = 1; i < argc; ++i) {
        checkCompilerOutput(argv[i]);
    }

    puts("GM206 program file and reflection checks passed");
    return 0;
}
