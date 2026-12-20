/* SPDX-License-Identifier: MPL-2.0 */
#ifndef GM206_RTG_UNIFORM_LAYOUT_H
#define GM206_RTG_UNIFORM_LAYOUT_H

#include <nvidia/program.h>

enum { RTG_UNIFORM_MAP_MAX = 1024 };

struct Gm206UniformLayout {
    uint32_t offset[2];
    uint16_t remaining;
    uint8_t components;
    uint8_t columns;
    bool sampler;
};

struct Gm206UniformMap {
    uint32_t first;
    uint32_t count;
    struct Gm206UniformLayout entries[];
};

static bool rtgUniformShape(uint32_t type, unsigned* components, unsigned* columns)
{
    *columns = 1;
    switch (type) {
        case 0x1404: case 0x1405: case 0x1406: case 0x8b56: *components = 1; return true;
        case 0x8b50: case 0x8b53: case 0x8b57: case 0x8dc6: *components = 2; return true;
        case 0x8b51: case 0x8b54: case 0x8b58: case 0x8dc7: *components = 3; return true;
        case 0x8b52: case 0x8b55: case 0x8b59: case 0x8dc8: *components = 4; return true;
        case 0x8b5a: *components = 2; *columns = 2; return true;
        case 0x8b5b: *components = 3; *columns = 3; return true;
        case 0x8b5c: *components = 4; *columns = 4; return true;
        case 0x8b65: *components = 3; *columns = 2; return true;
        case 0x8b66: *components = 4; *columns = 2; return true;
        case 0x8b67: *components = 2; *columns = 3; return true;
        case 0x8b68: *components = 4; *columns = 3; return true;
        case 0x8b69: *components = 2; *columns = 4; return true;
        case 0x8b6a: *components = 3; *columns = 4; return true;
        default: return false;
    }
}

static bool resolveUniformLayout(const struct NvidiaProgramSymbol* symbol, uint32_t displacement,
    struct Gm206UniformLayout* layout)
{
    // Every validated sampler stores a single texture unit per array element.
    bool sampler = symbol->kind == NVIDIA_SAMPLER;
    unsigned components = 1, columns = 1;
    if (!sampler && !rtgUniformShape(symbol->type, &components, &columns)) {
        return false;
    }

    uint32_t step = sampler ? 1 : columns * 4;
    unsigned shift = sampler ? 0 : 2;
    *layout = (struct Gm206UniformLayout){
        .offset = {
            symbol->vertex == UINT32_MAX ? UINT32_MAX : (symbol->vertex >> shift) + displacement * step,
            symbol->fragment == UINT32_MAX ? UINT32_MAX : (symbol->fragment >> shift) + displacement * step,
        },
        .remaining = symbol->array_size - displacement,
        .components = components,
        .columns = columns,
        .sampler = sampler,
    };
    return true;
}

static uint32_t measureUniformMap(const struct NvidiaProgram* program, uint32_t* first)
{
    uint32_t last = 0;
    *first = UINT32_MAX;

    for (uint32_t i = 0; i < program->symbol_count; ++i) {
        struct NvidiaProgramSymbol symbol;
        if (!getNvidiaProgramSymbol(program, i, &symbol) || symbol.kind == NVIDIA_ATTRIBUTE) {
            continue;
        }

        uint32_t end = symbol.location + symbol.array_size - 1;
        if (symbol.location < *first) {
            *first = symbol.location;
        }
        if (end > last) {
            last = end;
        }
        if (last - *first >= RTG_UNIFORM_MAP_MAX) {
            return 0;
        }
    }

    return *first <= last ? last - *first + 1 : 0;
}

static void populateUniformMap(const struct NvidiaProgram* program, struct Gm206UniformMap* map)
{
    for (uint32_t i = 0; i < program->symbol_count; ++i) {
        struct NvidiaProgramSymbol symbol;
        if (!getNvidiaProgramSymbol(program, i, &symbol) || symbol.kind == NVIDIA_ATTRIBUTE) {
            continue;
        }

        uint32_t start = symbol.location - map->first;
        for (uint32_t element = 0; element < symbol.array_size; ++element) {
            struct Gm206UniformLayout* layout = &map->entries[start + element];
            // Preserve the first matching symbol when reflection locations overlap.
            if (!layout->components) {
                resolveUniformLayout(&symbol, element, layout);
            }
        }
    }
}

static const struct Gm206UniformLayout* lookupUniformLayout(const struct NvidiaProgram* program,
    const struct Gm206UniformMap* map, uint32_t location, struct Gm206UniformLayout* fallback)
{
    if (map) {
        uint32_t index = location - map->first;
        if (index >= map->count || !map->entries[index].components) {
            return NULL;
        }
        return &map->entries[index];
    }

    for (uint32_t i = 0; i < program->symbol_count; ++i) {
        struct NvidiaProgramSymbol symbol;
        if (getNvidiaProgramSymbol(program, i, &symbol) && symbol.kind != NVIDIA_ATTRIBUTE &&
            location >= symbol.location && location - symbol.location < symbol.array_size) {
            return resolveUniformLayout(&symbol, location - symbol.location, fallback) ? fallback : NULL;
        }
    }

    return NULL;
}

static bool uniformUploadFits(const struct Gm206UniformLayout* layout, uint32_t elements, uint32_t bytes)
{
    // Validated NVGP symbols fit at most 64 KiB of constants per stage.
    return elements && elements <= layout->remaining && elements * layout->columns * layout->components * 4 == bytes;
}

#endif
