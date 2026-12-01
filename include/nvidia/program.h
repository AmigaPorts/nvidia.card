/* SPDX-License-Identifier: MPL-2.0 */
#ifndef NVIDIA_PROGRAM_H
#define NVIDIA_PROGRAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum NvidiaSymbolKind {
    NVIDIA_ATTRIBUTE = 1,
    NVIDIA_UNIFORM = 2,
    NVIDIA_SAMPLER = 3
};

struct NvidiaProgramStage {
    const uint8_t* image;   /* Little-endian SPHv3 header and native instructions. */
    uint32_t size;
    uint32_t registers;
    uint32_t uniform_bytes;
};

struct NvidiaProgramSymbol {
    enum NvidiaSymbolKind kind;
    const char* name;
    uint32_t type;          /* GLES type enum. */
    uint32_t array_size;
    uint32_t location;      /* Public GLES location. */
    uint32_t vertex;        /* Attribute slot, uniform CB0 byte offset, or sampler handle index. */
    uint32_t fragment;      /* UINT32_MAX means the stage does not use this symbol. */
};

struct NvidiaProgram {
    struct NvidiaProgramStage vertex;
    struct NvidiaProgramStage fragment;
    uint32_t symbol_count;
    const uint8_t* symbols;
    const char* strings;
};

/* On success the view borrows the caller's immutable file buffer. */
bool readNvidiaProgram(const void* data, size_t size, struct NvidiaProgram* program);
bool getNvidiaProgramSymbol(const struct NvidiaProgram* program, uint32_t index,
    struct NvidiaProgramSymbol* symbol);

#endif
