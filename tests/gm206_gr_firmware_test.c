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
