/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

enum Gm206GrFile {
    GM206_ACR_BL, GM206_ACR_LOAD, GM206_ACR_UNLOAD,
    GM206_FECS_BL, GM206_FECS_INST, GM206_FECS_DATA, GM206_FECS_SIG,
    GM206_GPCCS_BL, GM206_GPCCS_INST, GM206_GPCCS_DATA, GM206_GPCCS_SIG,
    GM206_GR_CTX, GM206_GR_NONCTX, GM206_GR_BUNDLE, GM206_GR_METHOD,
    GM206_GR_FILE_COUNT
};

struct Gm206Blob {
    const uint8_t* bytes;
    uint32_t size;
};

struct Gm206Bootloader {
    struct Gm206Blob code;
    uint32_t imem_start;
};

struct Gm206HsImage {
    struct Gm206Blob payload, signature;
    uint32_t signature_offset, normal_offset, normal_bytes;
    uint32_t secure_offset, secure_bytes, data_offset, data_bytes;
};

// A guest loader owns the input buffers. Views remain valid for their lifetime.
struct Gm206GrFirmware {
    struct Gm206Bootloader acr, fecs, gpccs;
    struct Gm206HsImage load, unload;
    const struct Gm206Blob* files;
};

extern const char* const gm206GrFileNames[GM206_GR_FILE_COUNT];

// Returns the first invalid file, or GM206_GR_FILE_COUNT on success.
// Authenticity is verified by the GPU when its signed ACR loader runs.
enum Gm206GrFile inspectGm206GrFirmware(const struct Gm206Blob files[GM206_GR_FILE_COUNT],
    struct Gm206GrFirmware* result);

#define GM206_WPR_ALIGNMENT 0x40000u

// Pass a null image and zero capacity to query the required VRAM allocation.
// The staging buffer must be separate from the input files. On error return
// zero without writing to it. GPU addresses refer to the final VRAM allocation.
uint32_t buildGm206GrWpr(const struct Gm206Blob files[GM206_GR_FILE_COUNT], uint64_t vram,
    uint8_t* image, uint32_t capacity);
