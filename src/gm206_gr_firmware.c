/* SPDX-License-Identifier: MIT */
/*
 * GM206 firmware formats follow Nouveau engine/gr/{gm200,gk20a}.c,
 * subdev/acr/{gm200,lsfw}.c, falcon/fw.c and include/nvfw/{fw,hs,acr,flcn}.h at
 * fe6ff8d5d675c01793b9f051d16055dd4aa75244.
 *
 * Copyright 2015, 2019, 2022 Red Hat Inc.
 * Copyright (c) 2014-2015, NVIDIA Corporation. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
#include "gm206_gr_firmware.h"

#include <stdbool.h>
#include <string.h>

#define MAXWELL_B 0xb197

const char* const gm206GrFileNames[GM206_GR_FILE_COUNT] = {
    "acr/bl.bin", "acr/ucode_load.bin", "acr/ucode_unload.bin",
    "gr/fecs_bl.bin", "gr/fecs_inst.bin", "gr/fecs_data.bin", "gr/fecs_sig.bin",
    "gr/gpccs_bl.bin", "gr/gpccs_inst.bin", "gr/gpccs_data.bin", "gr/gpccs_sig.bin",
    "gr/sw_ctx.bin", "gr/sw_nonctx.bin", "gr/sw_bundle_init.bin", "gr/sw_method_init.bin"
};

static uint32_t le32(const uint8_t* p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool fits(uint32_t size, uint32_t offset, uint32_t count)
{
    return offset <= size && count <= size - offset;
}

struct Container {
    uint32_t magic, size;
    const uint8_t* header;
    struct Gm206Blob data;
};

static bool readContainer(const struct Gm206Blob* file, unsigned header_size, struct Container* c)
{
    if (file->size < 24) {
        return false;
    }
    const uint8_t* p = file->bytes;
    c->magic = le32(p);
    c->size = le32(p + 8);
    if (!c->size && c->magic == 0x3b1d14f0) {
        c->size = file->size;
    }

    uint32_t header = le32(p + 12);
    uint32_t data = le32(p + 16);
    c->data.size = le32(p + 20);
    if ((c->magic != 0x3b1d14f0 && c->magic != 0x10de) || le32(p + 4) != 1 || c->size > file->size ||
        header < 24 || !fits(data, header, header_size) || !c->data.size || !fits(c->size, data, c->data.size)) {
        return false;
    }
    c->header = p + header;
    c->data.bytes = p + data;
    return true;
}

static bool bootloader(const struct Gm206Blob* file, bool graphics, struct Gm206Bootloader* out)
{
    struct Container c;
    if (!readContainer(file, 24, &c)) {
        return false;
    }

    uint32_t tag = le32(c.header);
    uint32_t offset = le32(c.header + 8);
    uint32_t size = le32(c.header + 12);
    if (!size || !fits(c.data.size, offset, size) || tag > UINT32_MAX >> 8 ||
        size > UINT32_MAX - (tag << 8) || !fits(c.data.size, le32(c.header + 16), le32(c.header + 20))) {
        return false;
    }
    // Graphics boot code starts at the payload base; its final DMA block is signed in full.
    if (graphics && (offset || size > UINT32_MAX - 255 || ((size + 255) & ~255u) > c.data.size)) {
        return false;
    }

    out->code = (struct Gm206Blob){c.data.bytes + offset, size};
    out->imem_start = tag << 8;
    return true;
}

static bool acrImage(const struct Gm206Blob* file, struct Gm206HsImage* out)
{
    struct Container c;
    if (!readContainer(file, 32, &c)) {
        return false;
    }

    const uint8_t* h = c.header;
    uint32_t location = le32(h + 16);
    uint32_t signature = le32(h + 20);
    if (c.magic == 0x10de) {
        if (!fits(c.size, location, 4) || !fits(c.size, signature, 4)) {
            return false;
        }
        location = le32(file->bytes + location);
        signature = le32(file->bytes + signature);
    }

    uint32_t sig_size = le32(h + 12);
    uint32_t load = le32(h + 24);
    uint32_t length = le32(h + 28);
    if (!sig_size || !fits(c.size, le32(h + 8), sig_size) || !fits(c.size, le32(h), le32(h + 4)) ||
        !fits(c.size - le32(h + 8), signature, sig_size) || !fits(c.size - le32(h), signature, sig_size) ||
        length < 20 || !fits(c.size, load, length)) {
        return false;
    }

    const uint8_t* l = file->bytes + load;
    uint32_t dmem = le32(l + 8);
    uint32_t dmem_size = le32(l + 12);
    uint32_t apps = le32(l + 16);
    if (!le32(l + 4) || !fits(c.data.size, le32(l), le32(l + 4)) || !fits(c.data.size, dmem, dmem_size) ||
        location < dmem || !fits(dmem_size, location - dmem, sig_size) || !apps || apps > (length - 20) / 8) {
        return false;
    }
    for (uint32_t i = 0; i < apps; ++i) {
        uint32_t size = le32(l + 20 + 4 * (apps + i));
        if (!size || !fits(c.data.size, le32(l + 20 + 4 * i), size)) {
            return false;
        }
    }

    uint32_t secure = le32(l + 20);
    uint32_t secure_bytes = le32(l + 20 + 4 * apps);
    if (secure > UINT32_MAX - 255) {
        return false;
    }

    *out = (struct Gm206HsImage){
        .payload = c.data,
        .signature = {file->bytes + le32(h + 8) + signature, sig_size},
        .signature_offset = location,
        .normal_offset = le32(l),
        .normal_bytes = le32(l + 4),
        .secure_offset = (secure + 255) & ~255u,
        .secure_bytes = secure_bytes,
        .data_offset = dmem,
        .data_bytes = dmem_size,
    };
    return true;
}

static bool methodTable(const struct Gm206Blob* file)
{
    if (file->size % 8) {
        return false;
    }
    for (uint32_t i = 0; i < file->size; i += 8) {
        if ((le32(file->bytes + i) & 0xffff) == MAXWELL_B) {
            return true;
        }
    }
    return false;
}

enum Gm206GrFile inspectGm206GrFirmware(const struct Gm206Blob files[GM206_GR_FILE_COUNT],
    struct Gm206GrFirmware* result)
{
    struct Gm206GrFirmware parsed = {.files = files};
    for (enum Gm206GrFile i = 0; i < GM206_GR_FILE_COUNT; ++i) {
        if (!files || !files[i].bytes || !files[i].size) {
            return i;
        }
        const struct Gm206Blob* f = &files[i];
        bool ok = true;
        switch (i) {
            case GM206_ACR_BL:
                ok = bootloader(f, false, &parsed.acr);
                break;
            case GM206_FECS_BL:
                ok = bootloader(f, true, &parsed.fecs);
                break;
            case GM206_GPCCS_BL:
                ok = bootloader(f, true, &parsed.gpccs);
                break;
            case GM206_ACR_LOAD:
                ok = acrImage(f, &parsed.load);
                break;
            case GM206_ACR_UNLOAD:
                ok = acrImage(f, &parsed.unload);
                break;
            case GM206_FECS_SIG:
            case GM206_GPCCS_SIG:
                ok = f->size == 76 && le32(f->bytes + 64) == 1 &&
                    le32(f->bytes + 72) == (i == GM206_FECS_SIG ? 2u : 3u);
                break;
            case GM206_GR_CTX:
                ok = f->size % 12 == 0;
                break;
            case GM206_GR_NONCTX:
            case GM206_GR_BUNDLE:
                ok = f->size % 8 == 0;
                break;
            case GM206_GR_METHOD:
                ok = methodTable(f);
                break;
            default:
                // The Falcon programs are opaque byte streams, including odd lengths.
                break;
        }
        if (!ok) {
            return i;
        }
    }

    if (result) {
        *result = parsed;
    }
    return GM206_GR_FILE_COUNT;
}

// Each v0 WPR header names a Falcon and points to its light-secure bootstrap
// (LSB) header. All offsets are relative to WPR except the two DMA addresses
// in the Falcon's bootloader data descriptor.
struct WprFalcon {
    uint32_t lsb, image, descriptor;
    uint32_t boot_size, inst_size, data_size;
};

static uint64_t alignUp(uint64_t value, uint32_t alignment)
{
    return (value + alignment - 1) & ~(uint64_t)(alignment - 1);
}

static bool layoutFalcon(const struct Gm206Bootloader* boot, const struct Gm206Blob* inst,
    const struct Gm206Blob* data, uint32_t* cursor, struct WprFalcon* layout)
{
    uint64_t lsb = alignUp(*cursor, 256);
    uint64_t image = alignUp(lsb + 76 + 12 * 4, 4096);
    uint64_t boot_size = alignUp(boot->code.size, 256);
    uint64_t inst_size = alignUp(inst->size, 256);
    uint64_t data_size = alignUp(data->size, 256);
    uint64_t descriptor = image + boot_size + inst_size + data_size;

    if (descriptor + 256 > UINT32_MAX) {
        return false;
    }

    *layout = (struct WprFalcon){lsb, image, descriptor, boot_size, inst_size, data_size};
    *cursor = descriptor + 256;
    return true;
}

static void put32(uint8_t* p, uint32_t value)
{
    p[0] = value;
    p[1] = value >> 8;
    p[2] = value >> 16;
    p[3] = value >> 24;
}

static void put64(uint8_t* p, uint64_t value)
{
    put32(p, value);
    put32(p + 4, value >> 32);
}

static void writeFalcon(uint8_t* image, uint8_t* header, uint64_t vram, const struct WprFalcon* f,
    const struct Gm206Bootloader* boot, const struct Gm206Blob* inst, const struct Gm206Blob* data,
    const struct Gm206Blob* signature, uint32_t flags)
{
    put32(header, le32(signature->bytes + 72));
    put32(header + 4, f->lsb);
    put32(header + 16, 1);  // COPY. The PMU verifies both Falcons at bootstrap.

    uint32_t code_size = f->boot_size + f->inst_size;
    uint8_t* tail = image + f->lsb + signature->size;
    memcpy(image + f->lsb, signature->bytes, signature->size);
    put32(tail, f->image);
    put32(tail + 4, code_size);
    put32(tail + 8, f->data_size);
    put32(tail + 12, f->boot_size);
    put32(tail + 16, boot->imem_start);
    put32(tail + 20, f->descriptor);
    put32(tail + 24, 256);
    put32(tail + 28, f->boot_size); // Application instruction offset and size
    put32(tail + 32, f->inst_size);
    put32(tail + 36, code_size);    // Application data offset and size
    put32(tail + 40, f->data_size);
    put32(tail + 44, flags);

    uint8_t* program = image + f->image;
    memcpy(program, boot->code.bytes, f->boot_size);
    memcpy(program + f->boot_size, inst->bytes, inst->size);
    memcpy(program + code_size, data->bytes, data->size);

    // Both Falcons use the microcode DMA context (0), with entry point 0.
    uint8_t* descriptor = image + f->descriptor;
    put64(descriptor + 36, vram + f->image + f->boot_size);
    put32(descriptor + 48, f->inst_size);
    put64(descriptor + 64, vram + f->image + code_size);
    put32(descriptor + 72, f->data_size);
}

uint32_t buildGm206GrWpr(const struct Gm206Blob files[GM206_GR_FILE_COUNT], uint64_t vram,
    uint8_t* image, uint32_t capacity)
{
    struct Gm206GrFirmware fw;
    struct WprFalcon fecs, gpccs;
    uint32_t cursor = 11 * 20; // Firmware reserves eleven WPR headers.

    if (inspectGm206GrFirmware(files, &fw) != GM206_GR_FILE_COUNT ||
        !layoutFalcon(&fw.fecs, &files[GM206_FECS_INST], &files[GM206_FECS_DATA], &cursor, &fecs) ||
        !layoutFalcon(&fw.gpccs, &files[GM206_GPCCS_INST], &files[GM206_GPCCS_DATA], &cursor, &gpccs)) {
        return 0;
    }

    uint64_t size = alignUp(cursor, GM206_WPR_ALIGNMENT);
    // ACR records both the start and the exclusive end in 256-byte units.
    if (size > UINT32_MAX || (vram & (GM206_WPR_ALIGNMENT - 1)) || vram >= (UINT64_C(1) << 40) - size) {
        return 0;
    }
    if (!image) {
        return capacity ? 0 : (uint32_t)size;
    }
    if (capacity < size) {
        return 0;
    }

    for (uint32_t i = 0; i < (uint32_t)size; ++i) {
        image[i] = 0;
    }
    writeFalcon(image, image, vram, &fecs, &fw.fecs, &files[GM206_FECS_INST], &files[GM206_FECS_DATA],
        &files[GM206_FECS_SIG], 0);
    writeFalcon(image, image + 20, vram, &gpccs, &fw.gpccs, &files[GM206_GPCCS_INST], &files[GM206_GPCCS_DATA],
        &files[GM206_GPCCS_SIG], 8); // GPCCS requires a privileged load.
    put32(image + 40, UINT32_MAX);
    return (uint32_t)size;
}
