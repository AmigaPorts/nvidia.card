/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_gr_firmware.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void put(uint8_t* p, uint32_t value)
{
    p[0] = value;
    p[1] = value >> 8;
    p[2] = value >> 16;
    p[3] = value >> 24;
}

static uint32_t get(const uint8_t* p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void checkFalcon(const struct Gm206Blob* files, enum Gm206GrFile index, const uint8_t* image,
    const uint8_t* header, uint64_t base)
{
    const struct Gm206Blob* bl = &files[index];
    const struct Gm206Blob* inst = &files[index + 1];
    const struct Gm206Blob* data = &files[index + 2];
    const struct Gm206Blob* sig = &files[index + 3];
    const uint8_t* bldesc = bl->bytes + get(bl->bytes + 12);
    uint32_t boot_size = (get(bldesc + 12) + 255) & ~255u;
    uint32_t code_size = (inst->size + 255) & ~255u;
    uint32_t data_size = (data->size + 255) & ~255u;

    assert(get(header) == get(sig->bytes + 72) && !get(header + 8) && !get(header + 12) && get(header + 16) == 1);
    const uint8_t* lsb = image + get(header + 4);
    assert(memcmp(lsb, sig->bytes, sig->size) == 0);
    const uint8_t* tail = lsb + sig->size;
    assert(get(tail + 4) == boot_size + code_size && get(tail + 8) == data_size);
    assert(get(tail + 12) == boot_size && get(tail + 16) == get(bldesc) * 256 && get(tail + 24) == 256);
    assert(get(tail + 28) == boot_size && get(tail + 32) == code_size);
    assert(get(tail + 36) == boot_size + code_size && get(tail + 40) == data_size);
    assert(get(tail + 44) == (index == GM206_GPCCS_BL ? 8u : 0u));

    uint32_t offset = get(tail);
    assert(!(offset & 4095) && get(tail + 20) == offset + boot_size + code_size + data_size);
    const uint8_t* program = image + offset;
    assert(memcmp(program, bl->bytes + get(bl->bytes + 16), boot_size) == 0);
    assert(memcmp(program + boot_size, inst->bytes, inst->size) == 0);
    assert(memcmp(program + boot_size + code_size, data->bytes, data->size) == 0);
    for (uint32_t i = inst->size; i < code_size; ++i) {
        assert(program[boot_size + i] == 0);
    }
    for (uint32_t i = data->size; i < data_size; ++i) {
        assert(program[boot_size + code_size + i] == 0);
    }

    const uint8_t* desc = image + get(tail + 20);
    uint64_t code_dma = get(desc + 36) | (uint64_t)get(desc + 40) << 32;
    uint64_t data_dma = get(desc + 64) | (uint64_t)get(desc + 68) << 32;
    assert(code_dma == base + offset + boot_size && data_dma == code_dma + code_size);
    assert(!get(desc + 32) && !get(desc + 44) && get(desc + 48) == code_size && !get(desc + 60));
    assert(get(desc + 72) == data_size);
}

static void testWpr(const struct Gm206Blob* files)
{
    uint64_t base = UINT64_C(0x101000000);
    uint32_t size = buildGm206GrWpr(files, 0, NULL, 0);
    assert(size && !(size & (GM206_WPR_ALIGNMENT - 1)));
    uint8_t* image = malloc((size_t)size + 1);
    assert(image);
    memset(image, 0xa5, size + 1);
    assert(!buildGm206GrWpr(files, base, image, size - 1));
    assert(!buildGm206GrWpr(files, base + 1, image, size));
    assert(!buildGm206GrWpr(files, (UINT64_C(1) << 40) - size, image, size));
    assert(!buildGm206GrWpr(files, UINT64_MAX, image, size));
    assert(!buildGm206GrWpr(files, base, NULL, size));
    for (uint32_t i = 0; i <= size; ++i) {
        assert(image[i] == 0xa5);
    }

    assert(buildGm206GrWpr(files, base, image, size) == size);
    assert(image[size] == 0xa5);
    assert(get(image + 4) == 0x100 && get(image + 40) == UINT32_MAX);
    for (unsigned i = 44; i < 256; ++i) {
        assert(image[i] == 0);
    }
    checkFalcon(files, GM206_FECS_BL, image, image, base);
    checkFalcon(files, GM206_GPCCS_BL, image, image + 20, base);
    free(image);
}

static void testFormats(void)
{
    uint8_t bytes[GM206_GR_FILE_COUNT][512] = {0};
    struct Gm206Blob files[GM206_GR_FILE_COUNT];
    for (unsigned i = 0; i < GM206_GR_FILE_COUNT; ++i) {
        uint8_t* p = bytes[i];
        files[i] = (struct Gm206Blob){p, 512};

        switch (i) {
            case GM206_ACR_BL:
            case GM206_FECS_BL:
            case GM206_GPCCS_BL:
                put(p, 0x3b1d14f0);
                put(p + 4, 1);
                put(p + 12, 32);
                put(p + 16, 64);
                put(p + 20, 448);
                put(p + 32, 7);
                put(p + 44, 256);
                break;
            case GM206_ACR_LOAD:
            case GM206_ACR_UNLOAD:
                put(p, 0x3b1d14f0);
                put(p + 4, 1);
                put(p + 12, 24);
                put(p + 16, 160);
                put(p + 20, 352);
                put(p + 24, 64);
                put(p + 28, 16);
                put(p + 32, 80);
                put(p + 36, 16);
                put(p + 40, 256);
                put(p + 48, 96);
                put(p + 52, 28);
                put(p + 100, 64);
                put(p + 104, 256);
                put(p + 108, 96);
                put(p + 112, 1);
                put(p + 116, 64);
                put(p + 120, 192);
                break;
            case GM206_FECS_SIG:
            case GM206_GPCCS_SIG:
                files[i].size = 76;
                put(p + 64, 1);
                put(p + 72, i == GM206_FECS_SIG ? 2 : 3);
                break;
            case GM206_GR_CTX:
                files[i].size = 12;
                break;
            case GM206_GR_METHOD:
                put(p, 0x1234b197);
                break;
        }
    }

    struct Gm206GrFirmware fw;
    assert(inspectGm206GrFirmware(files, &fw) == GM206_GR_FILE_COUNT);
    assert(fw.acr.code.bytes == bytes[GM206_ACR_BL] + 64 && fw.acr.code.size == 256);
    assert(fw.fecs.imem_start == 1792 && fw.files == files);

    // Signed bootloader padding can be nonzero. Application padding is zero.
    put(bytes[GM206_FECS_BL] + 44, 197);
    memset(bytes[GM206_FECS_BL] + 64, 0x53, 256);
    memset(bytes[GM206_FECS_INST], 0x6a, 511);
    files[GM206_FECS_INST].size = 511;
    testWpr(files);
    files[GM206_FECS_INST].size = UINT32_MAX;
    assert(!buildGm206GrWpr(files, 0, NULL, 0));
    files[GM206_FECS_INST].size = 511;
    put(bytes[GM206_FECS_BL] + 20, 200);
    assert(inspectGm206GrFirmware(files, NULL) == GM206_FECS_BL);
    put(bytes[GM206_FECS_BL] + 20, 448);

    for (enum Gm206GrFile i = 0; i < GM206_GR_FILE_COUNT; ++i) {
        struct Gm206Blob saved = files[i];
        files[i] = (struct Gm206Blob){0};
        assert(inspectGm206GrFirmware(files, NULL) == i);
        files[i] = saved;
    }

    files[GM206_FECS_SIG].bytes = bytes[GM206_GPCCS_SIG];
    assert(inspectGm206GrFirmware(files, NULL) == GM206_FECS_SIG);
    files[GM206_FECS_SIG].bytes = bytes[GM206_FECS_SIG];

    uint8_t* p = bytes[GM206_ACR_LOAD];
    put(p, 0x10de);
    put(p + 8, 512);
    put(p + 40, 128);
    put(p + 44, 132);
    put(p + 128, 256);
    assert(inspectGm206GrFirmware(files, NULL) == GM206_GR_FILE_COUNT);
    put(p + 40, 511);
    assert(inspectGm206GrFirmware(files, NULL) == GM206_ACR_LOAD);
    put(p + 40, 128);
    put(p + 112, UINT32_MAX);
    assert(inspectGm206GrFirmware(files, NULL) == GM206_ACR_LOAD);
    put(p + 112, 1);
    put(p + 116, 350);
    assert(inspectGm206GrFirmware(files, NULL) == GM206_ACR_LOAD);
    put(p + 116, 64);

    files[GM206_GR_CTX].size = 11;
    assert(inspectGm206GrFirmware(files, NULL) == GM206_GR_CTX);
    files[GM206_GR_CTX].size = 12;
    put(bytes[GM206_GR_METHOD], 0x1234a197);
    assert(inspectGm206GrFirmware(files, NULL) == GM206_GR_METHOD);
}

static void testDirectory(const char* root)
{
    struct Gm206Blob files[GM206_GR_FILE_COUNT];
    for (unsigned i = 0; i < GM206_GR_FILE_COUNT; ++i) {
        char path[1024];
        int n = snprintf(path, sizeof(path), "%s/%s", root, gm206GrFileNames[i]);
        assert(n > 0 && (unsigned)n < sizeof(path));
        FILE* file = fopen(path, "rb");
        assert(file);
        assert(!fseek(file, 0, SEEK_END));
        long len = ftell(file);
        assert(len > 0 && (unsigned long)len <= UINT32_MAX);
        rewind(file);
        uint8_t* data = malloc(len);
        assert(data && fread(data, 1, len, file) == (size_t)len);
        assert(!fclose(file));
        files[i] = (struct Gm206Blob){data, (uint32_t)len};
    }

    struct Gm206GrFirmware fw;
    enum Gm206GrFile invalid = inspectGm206GrFirmware(files, &fw);
    if (invalid != GM206_GR_FILE_COUNT) {
        fprintf(stderr, "Invalid firmware file: %s\n", gm206GrFileNames[invalid]);
        exit(EXIT_FAILURE);
    }
    printf("Accepted %u GM206 files; ACR/FECS/GPCCS boot code lengths %u/%u/%u bytes\n",
        GM206_GR_FILE_COUNT, fw.acr.code.size, fw.fecs.code.size, fw.gpccs.code.size);
    testWpr(files);
    printf("Verified both Falcon images in a %u-byte WPR allocation\n", buildGm206GrWpr(files, 0, NULL, 0));
    for (unsigned i = 0; i < GM206_GR_FILE_COUNT; ++i) {
        free((void*)files[i].bytes);
    }
}

int main(int argc, char** argv)
{
    testFormats();
    if (argc == 2) {
        testDirectory(argv[1]);
    }
    puts("GM206 graphics firmware bounds, signature identity and class tests passed");
    return 0;
}
