/* SPDX-License-Identifier: MPL-2.0 */
#ifndef GM206_PROGRAM_LAYOUT_H
#define GM206_PROGRAM_LAYOUT_H
#include <stdbool.h>
#include <stdint.h>

enum Gm206ProgramStage { GM206_VERTEX_STAGE = 1, GM206_FRAGMENT_STAGE = 5 };

struct Gm206CompiledStage {
    const uint8_t* image; /* 80-byte SPHv3 followed by scheduled little-endian SASS */
    uint32_t size;
    unsigned registers;
};

struct Gm206ProgramLayout {
    uint32_t vertex, fragment, end;
    bool vertex_point_size;
};

struct Gm206UniformBinding {
    uint64_t address;
    uint32_t size;
    uint8_t slot;
    enum Gm206ProgramStage stage;
};

unsigned encodeGm206SamplerPools(uint64_t image, uint64_t sampler, uint32_t* words, unsigned capacity);

/* Encode ordinary B197 shader state. The caller has already pinned the program
 * and every constant buffer in the queue's address space through completion. */
unsigned encodeGm206ProgramBinding(const struct Gm206ProgramLayout* layout,
    uint64_t base, unsigned vertex_registers, unsigned fragment_registers, bool points,
    const struct Gm206UniformBinding* uniforms, unsigned count, uint32_t* words,
    unsigned capacity);

/* Offsets are relative to the beginning of a 256-byte-aligned program region. */
bool layoutGm206Program(const struct Gm206CompiledStage* vertex,
    const struct Gm206CompiledStage* fragment, uint32_t capacity,
    struct Gm206ProgramLayout* result);

#endif
