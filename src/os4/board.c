/* SPDX-License-Identifier: MPL-2.0 */
/* OS4 callback ABI and registration adapted from AmigaPorts/virtiogfx.card
 * d7c413097e5f402866437ee1891c565dbf0d617d src/os4/board.c (MPL-2.0).
 * Display programming follows this driver's src/gm206_card.c. See LICENSE. */
#include "os4/board.h"

#include <devices/timer.h>
#include <interfaces/exec.h>
#include <interfaces/timer.h>

enum {
    BT_Prototype7 = 23,
    BIF_INTERNALMODESONLY = 1 << 11,
    BIF_HIRESSPRITE = 1 << 16,
    BIF_INDISPLAYCHAIN = 1 << 20,
    BIF_NOBLITTER = 1 << 24,
    BIF_SYSTEM2SCREENBLITS = 1 << 25,
    BIF_GRANTDIRECTACCESS = 1 << 26,
    BIF_PALETTESWITCH = 1 << 27,
    BIF_DACSWITCH = 1 << 28
};

static struct NvidiaBoard* instance(struct BoardInfo* board)
{
    return (struct NvidiaBoard*)board->CardData[0];
}

static bool supported(const struct BoardInfo* board, RGBFTYPE format)
{
    return (format == RGBFB_B8G8R8A8 && (board->RGBFormats & RGBFF_B8G8R8A8)) ||
        (format == RGBFB_R5G6B5PC && (board->RGBFormats & RGBFF_R5G6B5PC));
}

static bool updateDisplay(struct NvidiaBoard* card)
{
    return !card->selected || !card->timing || !card->surface.width ||
        setGm206Output(&card->output, card->timing, &card->surface, card->viewport, card->visible);
}

static BOOL setSwitch(struct BoardInfo* board, BOOL enabled)
{
    struct NvidiaBoard* card = instance(board);
    struct ExecIFace* exec = card->bus.exec;
    exec->ObtainSemaphore(&card->lock);
    BOOL previous = board->MoniSwitch;

    if (card->selected != !!enabled) {
        card->selected = !!enabled;
        if (enabled ? !updateDisplay(card) : (card->output.attached && !blankGm206Output(&card->output))) {
            card->selected = !enabled;
        }
    }

    board->MoniSwitch = card->selected;
    exec->ReleaseSemaphore(&card->lock);
    return previous;
}

static BOOL setDisplay(struct BoardInfo* board, BOOL enabled)
{
    struct NvidiaBoard* card = instance(board);
    struct ExecIFace* exec = card->bus.exec;
    exec->ObtainSemaphore(&card->lock);

    BOOL ok = !card->selected || !card->output.attached || displayGm206Output(&card->output, !!enabled);
    if (ok) {
        card->visible = !!enabled;
    }

    exec->ReleaseSemaphore(&card->lock);
    return ok;
}

static void setGeometry(struct BoardInfo* board, struct ModeInfo* mode, BOOL border)
{
    if (!mode || (mode->Depth != 16 && mode->Depth != 32)) {
        return;
    }

    struct NvidiaBoard* card = instance(board);
    unsigned index = mode->Depth == 16 ? HIGH_COLOR : TRUE_ALPHA;
    for (unsigned i = 0; i < card->count; ++i) {
        const struct NvidiaResolution* entry = &card->modes[i];
        if (!entry->resolution.Modes[index] || mode->Width != entry->timing.width ||
            mode->Height != entry->timing.height) {
            continue;
        }

        struct ExecIFace* exec = card->bus.exec;
        exec->ObtainSemaphore(&card->lock);
        if (card->timing != &entry->timing || board->Depth != mode->Depth) {
            card->surface.width = 0;
        }

        card->timing = &entry->timing;
        board->ModeInfo = mode;
        board->Depth = mode->Depth;
        board->Border = border;
        updateDisplay(card);
        exec->ReleaseSemaphore(&card->lock);
        return;
    }
}

static UWORD calculatePitch(struct BoardInfo* board, UWORD width, RGBFTYPE format)
{
    return supported(board, format) ? nvidiaPitch(width, format) : 0;
}

static APTR calculateMemory(struct BoardInfo* board, APTR memory, RGBFTYPE format)
{
    return supported(board, format) ? memory : NULL;
}

static ULONG compatibleFormats(struct BoardInfo* board, RGBFTYPE format)
{
    return supported(board, format) ? board->RGBFormats : 0;
}

static void setPanning(struct BoardInfo* board, UBYTE* memory, UWORD width, WORD x, WORD y, RGBFTYPE format)
{
    struct NvidiaBoard* card = instance(board);
    ULONG offset = (ULONG)memory - (ULONG)board->MemoryBase;
    UWORD pitch = calculatePitch(board, width, format);
    if (!pitch || !memory || x < 0 || y < 0 || offset >= board->MemorySize || (offset & 511)) {
        return;
    }

    struct ExecIFace* exec = card->bus.exec;
    exec->ObtainSemaphore(&card->lock);
    const struct NvidiaMode* mode = card->timing;
    bool rgb16 = format == RGBFB_R5G6B5PC;
    if (mode && board->Depth == (rgb16 ? 16 : 32) && y + mode->height <= UINT16_MAX) {
        // OS4 supplies no bitmap height. Validate the entire visible extent in
        // the DMA object, excluding its reserved notifier and LUT page.
        struct Gm206Surface surface = {
            .address = card->channel.pixels - card->channel.dma_base + offset,
            .bytes = board->MemorySize - offset,
            .pitch = pitch, .width = width, .height = y + mode->height,
            .format = rgb16 ? GM206_R5G6B5 : GM206_A8R8G8B8
        };
        struct Gm206Rect viewport = {x, y, mode->width, mode->height};
        UBYTE methods[GM206_SURFACE_COMMAND_BYTES];

        if (encodeGm206Scanout(card->output.head, GM206_SCANOUT_HANDLE, &surface, viewport, methods, sizeof(methods)) &&
            (!card->selected || setGm206Output(&card->output, mode, &surface, viewport, card->visible))) {
            card->surface = surface;
            card->viewport = viewport;
            board->RGBFormat = format;
            board->XOffset = x;
            board->YOffset = y;
        }
    }
    exec->ReleaseSemaphore(&card->lock);
}

static ULONG getClock(struct BoardInfo* board, struct ModeInfo* mode, ULONG index, RGBFTYPE format)
{
    (void)mode;
    struct NvidiaBoard* card = instance(board);
    return supported(board, format) && index < card->clock_count ? card->clocks[index] : 0;
}

static LONG resolveClock(struct BoardInfo* board, struct ModeInfo* mode, ULONG requested, RGBFTYPE format)
{
    if (!mode || !requested || !supported(board, format)) {
        return -1;
    }

    struct NvidiaBoard* card = instance(board);
    unsigned i = 0;
    while (i + 1 < card->clock_count && requested > card->clocks[i] +
            (card->clocks[i + 1] - card->clocks[i]) / 2) {
        ++i;
    }

    mode->PixelClock = card->clocks[i];
    return i;
}

static void setClock(struct BoardInfo* board)
{
    // The display supervisor commits the PLL together with the new scanout.
    (void)board;
}

static void setMemoryMode(struct BoardInfo* board, RGBFTYPE format)
{
    // Both formats share the linear BAR1 mapping.
    (void)board;
    (void)format;
}

static void setDAC(struct BoardInfo* board, RGBFTYPE format)
{
    if (supported(board, format)) {
        board->RGBFormat = format;
    }
}

static BOOL syncState(struct BoardInfo* board, BOOL expected)
{
    (void)expected;
    struct NvidiaBoard* card = instance(board);
    if (!card->output.attached || !card->selected) {
        return FALSE;
    }

    unsigned h = card->output.head;
    uint32_t line = readNvidiaMmio(&card->bus, 0x616340 + h * 0x800) & 0xffff;
    uint32_t end = readNvidiaMmio(&card->bus, 0x64041c + h * 0x300) >> 16;
    uint32_t start = readNvidiaMmio(&card->bus, 0x640420 + h * 0x300) >> 16;
    return line <= end || line > start;
}

static void waitSync(struct BoardInfo* board, BOOL end)
{
    struct NvidiaBoard* card = instance(board);
    if (!card->output.attached || !card->selected) {
        return;
    }

    struct EClockVal start, now;
    card->timer->ReadEClock(&start);
    while (syncState(board, end) == !!end) {
        card->timer->ReadEClock(&now);
        if (now.ev_lo - start.ev_lo >= card->frequency / 10) {
            break;
        }
    }
}

static void insertClock(struct NvidiaBoard* card, ULONG hz)
{
    unsigned i = 0;
    while (i < card->clock_count && card->clocks[i] < hz) {
        ++i;
    }
    if (i < card->clock_count && card->clocks[i] == hz) {
        return;
    }

    for (unsigned j = card->clock_count; j > i; --j) {
        card->clocks[j] = card->clocks[j - 1];
    }
    card->clocks[i] = hz;
    ++card->clock_count;
}

bool initNvidiaBoard(struct NvidiaBoard* card, ULONG firstID)
{
    struct BoardInfo* board = card->info;
    struct ExecIFace* exec = card->bus.exec;
    if (!board || board->CardData[0] || board->ResolutionsList.mlh_Head != (APTR)&board->ResolutionsList.mlh_Tail ||
        !collectNvidiaModes(card, firstID)) {
        return false;
    }

    board->BoardName = "GTX 960";
    board->BoardType = BT_Prototype7;
    board->GraphicsControllerType = 0;
    board->PaletteChipType = 0;
    board->BitsPerCannon = 8;
    board->Flags &= ~(0xffffUL | BIF_HIRESSPRITE | BIF_SYSTEM2SCREENBLITS | BIF_PALETTESWITCH | BIF_DACSWITCH);
    board->Flags |= BIF_INTERNALMODESONLY | BIF_INDISPLAYCHAIN | BIF_GRANTDIRECTACCESS | BIF_NOBLITTER;
    board->RGBFormats = RGBFF_R5G6B5PC;
    board->CardData[0] = (ULONG)card;
    board->SetSwitch = setSwitch;
    board->SetDisplay = setDisplay;
    board->SetGC = setGeometry;
    board->CalculateBytesPerRow = calculatePitch;
    board->CalculateMemory = calculateMemory;
    board->GetCompatibleFormats = compatibleFormats;
    board->SetPanning = setPanning;
    board->ResolvePixelClock = resolveClock;
    board->GetPixelClock = getClock;
    board->SetClock = setClock;
    board->SetMemoryMode = setMemoryMode;
    board->SetDAC = setDAC;
    board->GetVSyncState = syncState;
    board->WaitVerticalSync = waitSync;

    for (unsigned n = 0; n < card->count; ++n) {
        struct NvidiaResolution* entry = &card->modes[n];
        insertClock(card, entry->timing.pixel_clock_hz);
        if (entry->resolution.Modes[TRUE_ALPHA]) {
            board->RGBFormats |= RGBFF_B8G8R8A8;
        }
        exec->AddTail((struct List*)&board->ResolutionsList, &entry->resolution.Node);
    }

    board->SoftSpriteFlags = board->RGBFormats;
    for (unsigned i = 0; i < MODE_COUNT; ++i) {
        UWORD h = 0, v = 0, width = 0, height = 0;
        for (unsigned n = 0; n < card->count; ++n) {
            const struct ModeInfo* mode = card->modes[n].resolution.Modes[i];
            if (mode) {
                h = h > mode->HorTotal ? h : mode->HorTotal;
                v = v > mode->VerTotal ? v : mode->VerTotal;
                width = width > mode->Width ? width : mode->Width;
                height = height > mode->Height ? height : mode->Height;
            }
        }
        board->MaxHorValue[i] = h;
        board->MaxVerValue[i] = v;
        board->MaxHorResolution[i] = width;
        board->MaxVerResolution[i] = height;
        board->PixelClockCount[i] = width ? card->clock_count : 0;
    }

    card->visible = true;
    card->initialized = true;
    return true;
}
