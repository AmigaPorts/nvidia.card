/* SPDX-License-Identifier: MPL-2.0 */
// Run with a local GTX 960 VBIOS and an HDMI EDID advertising VIC 16.
// Neither input is included in the repository.
#include "os4/board.h"

#include <interfaces/exec.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { printf("Failed at line %d\n", __LINE__); return 1; } } while (0)

static unsigned locks, nodes;
static UBYTE rom[GM206_PROM_SIZE], edid[128 * 256];

static APTR allocate(struct ExecIFace* self, uint32 size, const struct TagItem* tags)
{
    (void)self;
    (void)tags;
    return calloc(1, size);
}

static void append(struct ExecIFace* self, struct List* list, struct Node* node)
{
    (void)self;
    node->ln_Pred = list->lh_TailPred;
    node->ln_Succ = (struct Node*)&list->lh_Tail;
    list->lh_TailPred->ln_Succ = node;
    list->lh_TailPred = node;
    ++nodes;
}

static void obtain(struct ExecIFace* self, struct SignalSemaphore* semaphore)
{
    (void)self;
    (void)semaphore;
    ++locks;
}

static void release(struct ExecIFace* self, struct SignalSemaphore* semaphore)
{
    (void)self;
    (void)semaphore;
    --locks;
}

static unsigned load(const char* path, UBYTE* buffer, unsigned size)
{
    FILE* file = fopen(path, "rb");
    if (!file) {
        return 0;
    }

    unsigned bytes = fread(buffer, 1, size, file);
    fclose(file);
    return bytes;
}

static void setChecksum(UBYTE* block)
{
    block[127] = 0;
    for (unsigned i = 0; i < 127; ++i) {
        block[127] -= block[i];
    }
}

static int checkBaseTimings(struct NvidiaBoard card)
{
    // EDID 1.3, no detailed timings. 1024x768 is listed at both 60 and
    // 75 Hz. The separate interlaced bit must never supply a mode.
    UBYTE base[128] = {
        0, 255, 255, 255, 255, 255, 255, 0,
        [18] = 1, [19] = 3, [35] = 1, [36] = 0x1a,
        [38] = 0x81, [39] = 0x00, [40] = 0x81, [41] = 0x80,
        [42] = 0x81, [43] = 0x00
    };
    setChecksum(base);
    card.edid = base;
    card.edid_size = sizeof(base);
    CHECK(collectNvidiaModes(&card, 0x50001000));
    CHECK(card.count == 4);
    unsigned seen = 0;
    for (unsigned i = 0; i < card.count; ++i) {
        const struct NvidiaMode* mode = &card.modes[i].timing;
        if (mode->width == 800 && mode->height == 600 && mode->pixel_clock_hz == 40000000) {
            seen |= 1;
        }
        if (mode->width == 1024 && mode->height == 768 && mode->pixel_clock_hz == 65000000) {
            seen |= 2;
        }
        if (mode->width == 1280 && mode->height == 800 && mode->pixel_clock_hz == 83500000) {
            seen |= 4;
        }
        if (mode->width == 1280 && mode->height == 1024 && mode->pixel_clock_hz == 108000000) {
            seen |= 8;
        }
    }
    free(card.modes);
    CHECK(seen == 15);

    // The 00 aspect code meant square pixels before EDID 1.3.
    base[19] = 2;
    base[35] = 0;
    base[36] = 0x10;
    setChecksum(base);
    card.modes = NULL;
    card.count = 0;
    CHECK(collectNvidiaModes(&card, 0x50001000) && card.count == 1);
    CHECK(card.modes[0].timing.width == 1280 && card.modes[0].timing.height == 1024);
    free(card.modes);
    return 0;
}

int main(int argc, char** argv)
{
    static struct ExecIFace exec = {
        .AllocVecTagList = allocate, .AddTail = append, .ObtainSemaphore = obtain, .ReleaseSemaphore = release
    };
    struct BoardInfo board = {.BoardNum = 7};
    struct NvidiaBoard card = {.bus.exec = &exec, .info = &board, .edid = edid};
    struct Gm206DisplayDirectory directory;
    CHECK(argc == 3);
    unsigned bytes = load(argv[1], rom, sizeof(rom));
    card.edid_size = load(argv[2], edid, sizeof(edid));
    CHECK(card.edid_size >= 256 && readGm206DisplayDirectory(rom, bytes, &directory));

    card.output.rom = rom;
    card.output.rom_size = directory.legacy_size;
    CHECK(findGm206Hdmi(rom, directory.legacy_size, 0, &card.output.port));
    card.output.binding.links = 1;
    card.channel.pixels = 0x3000;
    card.channel.dma_base = 0x2000;
    board.MemorySize = 16 * 1024 * 1024;
    board.MemoryBase = malloc(board.MemorySize);
    CHECK(board.MemoryBase);
    board.ResolutionsList.mlh_Head = (APTR)&board.ResolutionsList.mlh_Tail;
    board.ResolutionsList.mlh_TailPred = (APTR)&board.ResolutionsList.mlh_Head;

    CHECK(!checkBaseTimings(card));
    edid[127] ^= 1;
    CHECK(!initNvidiaBoard(&card, 0x50001000) && !card.modes && !nodes);
    edid[127] ^= 1;
    CHECK(!initNvidiaBoard(&card, UINT32_MAX) && !card.modes && !nodes);
    CHECK(initNvidiaBoard(&card, 0x50001000));
    CHECK(nodes == card.count && nodes && !card.selected && !locks);
    CHECK(!initNvidiaBoard(&card, 0x50001000));

    struct LibResolution* hd = NULL;
    for (unsigned i = 0; i < card.count; ++i) {
        struct LibResolution* r = &card.modes[i].resolution;
        CHECK(!memcmp(r->P96ID, "P96-7:", sizeof(r->P96ID)));
        CHECK(r->Node.ln_Name == (STRPTR)r->P96ID);
        CHECK(r->DisplayID == 0x50001000 + i * 0x10000 && r->BoardInfo == &board);
        CHECK(r->Modes[HIGH_COLOR] && r->Modes[TRUE_ALPHA]);
        struct ModeInfo mode = *r->Modes[HIGH_COLOR];
        LONG clock = board.ResolvePixelClock(&board, &mode, mode.PixelClock, RGBFB_R5G6B5PC);
        CHECK(clock >= 0 && board.GetPixelClock(&board, &mode, clock, RGBFB_R5G6B5PC) == card.modes[i].timing.pixel_clock_hz);
        printf("%u x %u at %lu Hz pixel clock\n", r->Width, r->Height, (unsigned long)mode.PixelClock);
        if (r->Width == 1920 && r->Height == 1080) {
            CHECK(!hd && mode.PixelClock == 148500000 && mode.HorTotal == 2200 && mode.VerTotal == 1125);
            hd = r;
        }
    }

    CHECK(hd && board.CalculateBytesPerRow(&board, 1920, RGBFB_R5G6B5PC) == 3840);
    CHECK(!board.CalculateBytesPerRow(&board, 16384, RGBFB_B8G8R8A8));
    CHECK(!board.CalculateBytesPerRow(&board, 1920, RGBFB_CLUT));
    board.SetGC(&board, hd->Modes[HIGH_COLOR], FALSE);
    board.SetPanning(&board, board.MemoryBase, 1920, 0, 0, RGBFB_R5G6B5PC);
    CHECK(card.surface.address == 4096 && card.surface.pitch == 3840 && card.surface.width == 1920);
    board.SetGC(&board, hd->Modes[TRUE_ALPHA], FALSE);
    CHECK(!card.surface.width);
    board.SetPanning(&board, board.MemoryBase + 1, 1920, 0, 0, RGBFB_B8G8R8A8);
    board.SetPanning(&board, board.MemoryBase, 1920, 1, 0, RGBFB_B8G8R8A8);
    board.SetPanning(&board, board.MemoryBase + board.MemorySize - 512, 1920, 0, 0, RGBFB_B8G8R8A8);
    board.SetPanning(&board, board.MemoryBase, 1920, 0, 0, RGBFB_R5G6B5PC);
    CHECK(!card.surface.width);
    board.SetPanning(&board, board.MemoryBase + 512, 2048, 128, 1, RGBFB_B8G8R8A8);
    CHECK(card.surface.address == 4608 && card.surface.pitch == 8192 && card.surface.height == 1081);
    CHECK(board.XOffset == 128 && board.YOffset == 1 && board.SetDisplay(&board, FALSE) && !card.visible);
    CHECK(!board.SetSwitch(&board, TRUE) && !card.selected && !board.MoniSwitch && !locks);
    free(card.modes);
    free(board.MemoryBase);
    return 0;
}
