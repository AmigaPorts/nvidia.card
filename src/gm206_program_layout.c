/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_program_layout.h"

static bool placeStage(const struct Gm206CompiledStage* binary,
    enum Gm206ProgramStage stage, uint32_t cursor, uint32_t limit, uint32_t* start)
{
    enum { HEADER_BYTES = 80, INSTRUCTION_ALIGNMENT = 128 };
    if (!binary || !binary->image || !binary->registers || binary->registers > 255 ||
        binary->size < HEADER_BYTES + 16 || (binary->size & 7)) {
        return false;
    }

    /* A Maxwell group begins with a scheduling word and up to three instructions. */
    if ((binary->size - HEADER_BYTES) % 32 == 8) {
        return false;
    }

    uint32_t header = binary->image[0] | ((uint32_t)binary->image[1] << 8);
    unsigned type = stage == GM206_VERTEX_STAGE ? 1 : 2;
    if ((header & 31) != type || ((header >> 5) & 31) != 3 || ((header >> 10) & 15) != stage) {
        return false;
    }

    uint32_t padding = (0u - cursor - HEADER_BYTES) & (INSTRUCTION_ALIGNMENT - 1);
    if (cursor > limit || padding > limit - cursor || binary->size > limit - cursor - padding) {
        return false;
    }

    *start = cursor + padding;
    return true;
}

bool layoutGm206Program(const struct Gm206CompiledStage* vertex,
    const struct Gm206CompiledStage* fragment, uint32_t capacity,
    struct Gm206ProgramLayout* result)
{
    struct Gm206ProgramLayout layout;
    if (!result || !placeStage(vertex, GM206_VERTEX_STAGE, 0, capacity, &layout.vertex) ||
        !placeStage(fragment, GM206_FRAGMENT_STAGE, layout.vertex + vertex->size, capacity, &layout.fragment)) {
        return false;
    }

    layout.end = layout.fragment + fragment->size;
    /* The SPHv3 type-1 output map declares point size at bit 427. */
    layout.vertex_point_size = (vertex->image[427 / 8] & (1u << (427 % 8))) != 0;
    *result = layout;
    return true;
}

static uint32_t method(unsigned address, unsigned count)
{
    return UINT32_C(0x20000000) | count << 16 | address >> 2;
}

unsigned encodeGm206SamplerPools(uint64_t image, uint64_t sampler, uint32_t* words, unsigned capacity)
{
    const uint64_t limit = UINT64_C(1) << 40;
    if (!words || ((image | sampler) & 511) || image > limit - 1024 || sampler > limit - 1024) {
        return 0;
    }

    /* Each stage owns 16 descriptors. Linked mode selects the sampler from the
     * image index. The selected stage's CB1 supplies that index for TEX. */
    const uint32_t packet[] = {
        method(0x0f10, 1), 1,
        method(0x1574, 3), (uint32_t)(image >> 32), (uint32_t)image, 31,
        method(0x155c, 3), (uint32_t)(sampler >> 32), (uint32_t)sampler, 31,
        method(0x1234, 1), 1, method(0x2608, 1), 1,
        method(0x1330, 1), 0, method(0x1334, 1), 0, method(0x1338, 1), 0
    };
    unsigned size = sizeof(packet) / sizeof(*packet);
    if (capacity < size) {
        return 0;
    }
    for (unsigned i = 0; i < size; ++i) {
        words[i] = packet[i];
    }
    return size;
}

unsigned encodeGm206ProgramBinding(const struct Gm206ProgramLayout* layout,
    uint64_t base, unsigned vertex_registers, unsigned fragment_registers, bool points,
    const struct Gm206UniformBinding* uniforms, unsigned count, uint32_t* words,
    unsigned capacity)
{
    const uint64_t limit = UINT64_C(1) << 40;
    const unsigned setup = 15 + (points && layout ? (layout->vertex_point_size ? 2 : 4) : 0);

    if (!layout || !words || (base & 255) || base >= limit || layout->end > limit - base ||
        (layout->vertex & 127) != 48 || (layout->fragment & 127) != 48 ||
        layout->vertex >= layout->fragment || layout->fragment >= layout->end ||
        vertex_registers < 4 || vertex_registers > 255 || fragment_registers < 4 || fragment_registers > 255 ||
        (count && !uniforms) || capacity < setup || count > (capacity - setup) / 6) {
        return 0;
    }

    uint32_t vertex_slots = 0, fragment_slots = 0;
    for (unsigned i = 0; i < count; ++i) {
        const struct Gm206UniformBinding* u = &uniforms[i];
        if ((u->stage != GM206_VERTEX_STAGE && u->stage != GM206_FRAGMENT_STAGE) ||
            u->slot >= 16 || u->size > 65536 || !u->size || (u->size & 255) ||
            (u->address & 255) || u->address >= limit || u->size > limit - u->address) {
            return 0;
        }
        uint32_t* used = u->stage == GM206_VERTEX_STAGE ? &vertex_slots : &fragment_slots;
        uint32_t bit = 1u << u->slot;
        if (*used & bit) {
            return 0;
        }
        *used |= bit;
    }

    uint32_t* p = words;
    *p++ = method(0x1608, 2);
    *p++ = base >> 32;
    *p++ = base;
    *p++ = method(0x021c, 1);
    *p++ = 0x1011;
    *p++ = method(0x2040, 4);
    *p++ = 0x11;
    *p++ = layout->vertex;
    *p++ = 0;
    *p++ = vertex_registers;
    *p++ = method(0x2140, 4);
    *p++ = 0x51;
    *p++ = layout->fragment;
    *p++ = 0;
    *p++ = fragment_registers;
    if (points) {
        *p++ = method(0x1910, 1); // SET_ATTRIBUTE_POINT_SIZE
        *p++ = layout->vertex_point_size;
        if (!layout->vertex_point_size) {
            *p++ = method(0x1518, 1); // SET_POINT_SIZE
            *p++ = 0x3f800000; // One pixel when the shader provides no size.
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        const struct Gm206UniformBinding* u = &uniforms[i];
        unsigned group = u->stage == GM206_VERTEX_STAGE ? 0 : 4;
        *p++ = method(0x2380, 3);
        *p++ = u->size;
        *p++ = u->address >> 32;
        *p++ = u->address;
        *p++ = method(0x2410 + group * 32, 1);
        *p++ = (uint32_t)u->slot << 4 | 1;
    }
    return p - words;
}
