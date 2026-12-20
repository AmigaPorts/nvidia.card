/* SPDX-License-Identifier: MPL-2.0 */
#include <nvidia/program.h>

enum {
    FILE_HEADER_BYTES = 40,
    STAGE_BYTES = 24,
    SYMBOL_BYTES = 28,
    SPH_BYTES = 80
};

struct FileRange {
    uint32_t offset;
    uint32_t size;
};

static uint32_t readWord(const uint8_t* data)
{
    return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
        ((uint32_t)data[2] << 8) | data[3];
}

static bool tableRange(uint32_t offset, uint32_t count, uint32_t stride,
    uint32_t limit, struct FileRange* range)
{
    if ((offset & 3) || offset > limit || count > (limit - offset) / stride) {
        return false;
    }

    range->offset = offset;
    range->size = count * stride;
    return true;
}

static bool overlaps(struct FileRange a, struct FileRange b)
{
    return a.size && b.size && a.offset < b.offset + b.size && b.offset < a.offset + a.size;
}

static bool readStage(const uint8_t* data, uint32_t limit, const uint8_t* record,
    struct FileRange* image, struct NvidiaProgram* program)
{
    uint32_t stage = readWord(record);
    uint32_t bytes = readWord(record + 8);
    uint32_t registers = readWord(record + 12);
    uint32_t uniforms = readWord(record + 16);

    if ((stage != 1 && stage != 5) || registers < 4 || registers > 255 ||
        uniforms > 65536 || (uniforms & 15) || readWord(record + 20) != 0 ||
        bytes < SPH_BYTES + 16 || (bytes & 7) || (bytes - SPH_BYTES) % 32 == 8 ||
        !tableRange(readWord(record + 4), bytes, 1, limit, image)) {
        return false;
    }

    struct NvidiaProgramStage* target = stage == 1 ? &program->vertex : &program->fragment;
    const uint8_t* code = data + image->offset;
    unsigned header = code[0] | ((unsigned)code[1] << 8);
    unsigned type = stage == 1 ? 1 : 2;

    if (target->image || (header & 31) != type || ((header >> 5) & 31) != 3 ||
        ((header >> 10) & 15) != stage) {
        return false;
    }

    *target = (struct NvidiaProgramStage){ code, bytes, registers, uniforms };
    return true;
}

bool getNvidiaProgramSymbol(const struct NvidiaProgram* program, uint32_t index,
    struct NvidiaProgramSymbol* symbol)
{
    if (!program || index >= program->symbol_count || !symbol) {
        return false;
    }

    const uint8_t* row = program->symbols + index * SYMBOL_BYTES;
    symbol->kind = readWord(row);
    symbol->name = program->strings + readWord(row + 4);
    symbol->type = readWord(row + 8);
    symbol->array_size = readWord(row + 12);
    symbol->location = readWord(row + 16);
    symbol->vertex = readWord(row + 20);
    symbol->fragment = readWord(row + 24);
    return true;
}

/* Return the number of vec4 slots per element in the compiler's default
 * uniform layout. A matrix occupies one slot per column. */
static unsigned elementSlots(uint32_t type)
{
    switch (type) {
        case 0x1404: case 0x1405: case 0x1406:       /* int, uint, float */
        case 0x8b50: case 0x8b51: case 0x8b52:       /* vec2..4 */
        case 0x8b53: case 0x8b54: case 0x8b55:       /* ivec2..4 */
        case 0x8b56: case 0x8b57: case 0x8b58: case 0x8b59: /* bool, bvec2..4 */
        case 0x8dc6: case 0x8dc7: case 0x8dc8:       /* uvec2..4 */
            return 1;
        case 0x8b5a: case 0x8b65: case 0x8b66:       /* mat2, mat2x3, mat2x4 */
            return 2;
        case 0x8b5b: case 0x8b67: case 0x8b68:       /* mat3, mat3x2, mat3x4 */
            return 3;
        case 0x8b5c: case 0x8b69: case 0x8b6a:       /* mat4, mat4x2, mat4x3 */
            return 4;
        default:
            return 0;
    }
}

static bool uniformFits(uint32_t offset, uint32_t slots, uint32_t bytes)
{
    return offset == UINT32_MAX ||
        (!(offset & 15) && offset <= bytes && slots <= (bytes - offset) / 16);
}

static bool validSymbol(const struct NvidiaProgram* program, uint32_t index, uint32_t strings_size,
    struct NvidiaProgramSymbol* symbol)
{
    const uint8_t* row = program->symbols + index * SYMBOL_BYTES;
    uint32_t name = readWord(row + 4);
    if (name >= strings_size || !program->strings[name]) {
        return false;
    }

    while (name < strings_size && program->strings[name]) {
        ++name;
    }

    getNvidiaProgramSymbol(program, index, symbol);
    if (symbol->kind == NVIDIA_SAMPLER) {
        return name < strings_size && (symbol->type == 0x8b5e || symbol->type == 0x8b60) && /* 2D or cube */
            symbol->array_size && symbol->array_size <= 16 &&
            symbol->location <= (uint32_t)INT32_MAX - (symbol->array_size - 1) &&
            (symbol->vertex != UINT32_MAX || symbol->fragment != UINT32_MAX) &&
            (symbol->vertex == UINT32_MAX || symbol->vertex <= 16 - symbol->array_size) &&
            (symbol->fragment == UINT32_MAX || symbol->fragment <= 16 - symbol->array_size);
    }

    unsigned slots = elementSlots(symbol->type);
    if (name == strings_size || !slots || !symbol->array_size ||
        symbol->array_size > UINT32_MAX / slots || symbol->location > INT32_MAX) {
        return false;
    }

    slots *= symbol->array_size;
    if (symbol->kind == NVIDIA_ATTRIBUTE) {
        return symbol->fragment == UINT32_MAX && symbol->vertex < 16 &&
            slots <= 16 - symbol->vertex && symbol->location < 16 && slots <= 16 - symbol->location;
    }

    return symbol->kind == NVIDIA_UNIFORM &&
        symbol->array_size - 1 <= (uint32_t)INT32_MAX - symbol->location &&
        (symbol->vertex != UINT32_MAX || symbol->fragment != UINT32_MAX) &&
        uniformFits(symbol->vertex, slots, program->vertex.uniform_bytes) &&
        uniformFits(symbol->fragment, slots, program->fragment.uniform_bytes);
}

bool readNvidiaProgram(const void* buffer, size_t size, struct NvidiaProgram* result)
{
    const uint8_t* data = buffer;
    if (!data || !result || size < FILE_HEADER_BYTES ||
        readWord(data) != UINT32_C(0x4e564750) || readWord(data + 4) != 1 ||
        readWord(data + 8) != size || readWord(data + 12) != 0x126 || readWord(data + 16) != 2) {
        return false;
    }

    struct NvidiaProgram program = {0};
    struct FileRange ranges[6] = {{0, FILE_HEADER_BYTES}};
    program.symbol_count = readWord(data + 24);
    if (!tableRange(readWord(data + 20), 2, STAGE_BYTES, size, &ranges[1]) ||
        !tableRange(readWord(data + 28), program.symbol_count, SYMBOL_BYTES, size, &ranges[2]) ||
        !tableRange(readWord(data + 32), readWord(data + 36), 1, size, &ranges[3])) {
        return false;
    }

    for (unsigned i = 0; i < 2; ++i) {
        if (!readStage(data, size, data + ranges[1].offset + i * STAGE_BYTES, &ranges[4 + i], &program)) {
            return false;
        }
    }

    for (unsigned i = 1; i < 6; ++i) {
        for (unsigned j = 0; j < i; ++j) {
            if (overlaps(ranges[i], ranges[j])) {
                return false;
            }
        }
    }

    program.symbols = data + ranges[2].offset;
    program.strings = (const char*)data + ranges[3].offset;
    uint32_t used_vertex = 0, used_fragment = 0;
    for (uint32_t i = 0; i < program.symbol_count; ++i) {
        struct NvidiaProgramSymbol symbol;
        if (!validSymbol(&program, i, ranges[3].size, &symbol)) {
            return false;
        }
        if (symbol.kind == NVIDIA_SAMPLER) {
            uint32_t mask = (UINT32_C(1) << symbol.array_size) - 1;
            uint32_t vertex = symbol.vertex == UINT32_MAX ? 0 : mask << symbol.vertex;
            uint32_t fragment = symbol.fragment == UINT32_MAX ? 0 : mask << symbol.fragment;
            if ((used_vertex & vertex) || (used_fragment & fragment)) {
                return false;
            }
            used_vertex |= vertex;
            used_fragment |= fragment;
        }
    }

    *result = program;
    return true;
}
