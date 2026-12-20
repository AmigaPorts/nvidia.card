/* SPDX-License-Identifier: MPL-2.0 */
// NVIDIA Picasso96 driver. Library organization follows VideoCore.card
// by Michal Schulz (MPL-2.0). Both PCI libraries expose the same 68k API.
#include "control.h"
#include "render.h"
#include "gm206_card.h"

#include <stddef.h>
#include <exec/memory.h>
#include <exec/resident.h>
#include <boardinfo.h>

#define __NOLIBBASE__
#include <proto/exec.h>
#include <proto/dos.h>
#include <dos/var.h>
#include <proto/pcie.h>

LONG __attribute__((used, section(".text.entry"))) doNotExecute(void)
{
    return -1;
}

extern const char rom_end;
static const char device_name[] = LIBRARY_NAME;
static const char device_id[] = VERSION_STRING;
#define BOARD_NAME "8600 GT"
static const char board_name[] = BOARD_NAME;

// rtg.library 40 appends the decimal board number and "-P96Mode" to this name.
_Static_assert(sizeof(board_name) + sizeof("65535-P96Mode") - 1 <= sizeof(((struct LibResolution*)0)->Name),
    "Picasso96 preview name must fit the resolution record");
static const ULONG init_table[];

struct NvidiaBase {
    struct CardBase card;
    struct List boards;
    struct List gm206_boards;
};

const struct Resident cardResident __attribute__((used, aligned(2))) = {RTC_MATCHWORD, (struct Resident*)&cardResident,
    (APTR)&rom_end, RTF_AUTOINIT, LIBRARY_VERSION, NT_LIBRARY, 0, (APTR)device_name, (APTR)device_id, (APTR)init_table};

static struct G84Card* findInstance(struct NvidiaBase* base, struct BoardInfo* board)
{
    for (struct Node* node = base->boards.lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct G84Card* card = (APTR)node;

        if (card->board == board) {
            return card;
        }
    }
    return NULL;
}

static BOOL findCard(struct BoardInfo* board asm("a0"), struct NvidiaBase* base asm("a6"))
{
    struct ExecBase* SysBase = base->card.ExecBase;

    if (!board || findInstance(base, board) || findGm206Board(&base->gm206_boards, board)) {
        return FALSE;
    }
    struct Library* PCIEBase = openNvidiaPci(SysBase);

    if (!PCIEBase) {
        return FALSE;
    }
    struct G84Card* instance = AllocMem(sizeof(*instance), MEMF_PUBLIC | MEMF_CLEAR);

    if (!instance) {
        CloseLibrary(PCIEBase);
        return FALSE;
    }
    struct pci_dev* device = NULL;

    while ((device = pci_find_device(0x10de, 0x0402, device))) {
        instance->exec = SysBase;
        if (claimNvidiaRegisters(PCIEBase, device, &instance->pci, TRUE) == NVIDIA_PCI_OK && acquireG84(instance)) {
            instance->board = board;
            board->MemoryBase = instance->memory;
            board->MemorySize = instance->lut;
            if (instance->lut >= G84_DRAWING_BYTES + 0x800000) {
                instance->render_base = (instance->lut - G84_DRAWING_BYTES) & ~0xffffUL;
                board->MemorySize = instance->render_base;
            }
            board->RegisterBase = instance->pci.registers;
            board->MemoryIOBase = instance->pci.registers;
            board->MemorySpaceBase = board->MemoryBase;
            board->MemorySpaceSize = board->MemorySize;
            AddTail(&base->boards, &instance->node);
            return TRUE;
        }
        if (!releaseG84(instance)) {
            // Keep the owner node and library alive if release cannot complete.
            AddTail(&base->boards, &instance->node);
            return FALSE;
        }
    }
    FreeMem(instance, sizeof(*instance));
    return findGm206Card(&base->gm206_boards, board, SysBase, PCIEBase);
}

static unsigned formatDepth(const struct BoardInfo* board, RGBFTYPE format)
{
    if (format == RGBFB_CLUT && (board->RGBFormats & RGBFF_CLUT)) {
        return 8;
    }

    switch (format) {
        case RGBFB_R5G6B5PC:
            return 16;
        case RGBFB_B8G8R8A8:
            return 32;
        default:
            return 0;
    }
}

static UWORD calculatePitch(struct BoardInfo* board asm("a0"), UWORD width asm("d0"), UWORD height asm("d1"),
    struct ModeInfo* mode asm("a1"), RGBFTYPE format asm("d7"))
{
    (void)height;
    (void)mode;
    unsigned depth = formatDepth(board, format);
    ULONG pitch = ((ULONG)width * ((depth + 7) / 8) + 255) & ~255UL;

    return depth && pitch <= 0xff00 ? pitch : 0;
}

static APTR calculateMemory(struct BoardInfo* board asm("a0"), APTR memory asm("a1"),
    struct RenderInfo* render asm("d0"), RGBFTYPE format asm("d7"))
{
    (void)render;
    return formatDepth(board, format) ? memory : NULL;
}

static ULONG compatibleFormats(struct BoardInfo* board asm("a0"), RGBFTYPE format asm("d7"))
{
    return formatDepth(board, format) ? board->RGBFormats : 0;
}

static void setDAC(struct BoardInfo* board asm("a0"), UWORD region asm("d0"), RGBFTYPE format asm("d7"))
{
    (void)region;
    if (formatDepth(board, format)) {
        board->RGBFormat = format;
    }
}

static void setGeometry(struct BoardInfo* board asm("a0"), struct ModeInfo* mode asm("a1"), BOOL border asm("d0"))
{
    struct G84Card* card = (APTR)board->CardData[0];
    if (programG84(card, mode)) {
        board->ModeInfo = mode;
        board->Depth = mode->Depth;
        board->Border = border;
    }
}

static void setPanning(struct BoardInfo* board asm("a0"), UBYTE* memory asm("a1"), UWORD width asm("d0"),
    UWORD height asm("d3"), WORD x asm("d1"), WORD y asm("d2"), RGBFTYPE format asm("d7"))
{
    // Height in D3 is available only in recent rtg.library versions.
    (void)height;
    struct ModeInfo* mode = board->ModeInfo;
    unsigned bytes = formatDepth(board, format) / 8;
    ULONG pitch = calculatePitch(board, width, 0, NULL, format);
    ULONG offset = (ULONG)memory - (ULONG)board->MemoryBase;

    if (!mode || !bytes || !pitch || offset >= board->MemorySize || x < 0 || y < 0 || (ULONG)x + mode->Width > width ||
        (offset & (bytes - 1))) {
        return;
    }
    ULONG origin_x = (offset & 255) / bytes + x;
    ULONG rows = (ULONG)y + mode->Height;
    uint64_t end = offset + (uint64_t)(rows - 1) * pitch + (ULONG)(x + mode->Width) * bytes;
    if (end > board->MemorySize || rows > 65535 || origin_x + mode->Width > pitch / bytes) {
        return;
    }
    if (panG84((APTR)board->CardData[0], offset & ~255UL, pitch, pitch / bytes, rows, origin_x, y)) {
        board->XOffset = x;
        board->YOffset = y;
    }
}

static BOOL setDisplay(struct BoardInfo* board asm("a0"), BOOL enabled asm("d0"))
{
    return displayG84((APTR)board->CardData[0], enabled);
}

static BOOL setSwitch(struct BoardInfo* board asm("a0"), BOOL enabled asm("d0"))
{
    BOOL previous = board->MoniSwitch;
    struct G84Card* card = (APTR)board->CardData[0];

    if (!(board->Flags & BIF_INDISPLAYCHAIN) || switchG84Output(card, enabled)) {
        board->MoniSwitch = !!enabled;
    }
    return previous;
}

static LONG resolveClock(struct BoardInfo* board asm("a0"), struct ModeInfo* mode asm("a1"), ULONG requested asm("d0"),
    RGBFTYPE format asm("d7"))
{
    struct G84Card* card = (APTR)board->CardData[0];
    if (!card || !card->clock_count || !mode || !requested || !formatDepth(board, format)) {
        return -1;
    }
    unsigned best = 0;
    ULONG distance = ~0UL;
    for (unsigned i = 0; i < card->clock_count; ++i) {
        ULONG hz = card->clocks[i].hz;
        ULONG difference = hz > requested ? hz - requested : requested - hz;
        if (difference < distance) {
            best = i;
            distance = difference;
        }
    }
    mode->PixelClock = card->clocks[best].hz;
    return best;
}

static ULONG getClock(struct BoardInfo* board asm("a0"), struct ModeInfo* mode asm("a1"), ULONG index asm("d0"),
    RGBFTYPE format asm("d7"))
{
    struct G84Card* card = (APTR)board->CardData[0];
    (void)mode;
    return card && formatDepth(board, format) && index < card->clock_count ? card->clocks[index].hz : 0;
}

static void setClock(struct BoardInfo* board asm("a0"))
{
    // The display supervisor programs the clock during the atomic mode update.
    (void)board;
}

static void setMemoryMode(struct BoardInfo* board asm("a0"), RGBFTYPE format asm("d7"))
{
    // All formats share the same byte-addressable BAR1.
    (void)board;
    (void)format;
}

static void setColors(struct BoardInfo* board asm("a0"), UWORD first asm("d0"), UWORD count asm("d1"))
{
    // Neither advertised pixel format indexes the P96 colour map.
    (void)board;
    (void)first;
    (void)count;
}

static void waitSync(struct BoardInfo* board asm("a0"), BOOL end asm("d0"))
{
    waitG84((APTR)board->CardData[0], end);
}

static BOOL syncState(struct BoardInfo* board asm("a0"), BOOL expected asm("d0"))
{
    (void)expected;
    return blankG84((APTR)board->CardData[0]);
}

// Publish the raw E-EDID for preferences tools in volatile ENV: only.
static void publishEdid(struct G84Card* card, struct ExecBase* SysBase, unsigned unit)
{
    struct DosLibrary* DOSBase = (APTR)OpenLibrary("dos.library", 37);
    if (!DOSBase) {
        return;
    }
    static const char hex[] = "0123456789abcdef";
    char name[] = "P96-" BOARD_NAME "-0000.edid";
    for (unsigned i = 0; i < 4; ++i) {
        name[sizeof(name) - 7 - i] = hex[(unit >> (4 * i)) & 15];
    }

    UBYTE first[128];
    UBYTE* data = NULL;
    BOOL ok = readG84Edid(card, card->output.ddc, 0, first) && !first[0] && !first[7] && first[18] == 1;
    for (unsigned i = 1; ok && i < 7; ++i) {
        ok = first[i] == 255;
    }
    if (ok) {
        unsigned blocks = (unsigned)first[126] + 1;
        data = AllocVec(blocks * 128, MEMF_PUBLIC);
        ok = data != NULL;
        if (ok) {
            CopyMem(first, data, 128);
            for (unsigned i = 1; ok && i < blocks; ++i) {
                ok = readG84Edid(card, card->output.ddc, i, data + 128 * i);
            }
            if (ok) {
                ok = SetVar(name, (CONST_STRPTR)data, blocks * 128, GVF_GLOBAL_ONLY | GVF_BINARY_VAR);
            }
        }
    }
    if (!ok) {
        DeleteVar(name, GVF_GLOBAL_ONLY);
    }
    if (data) {
        FreeVec(data);
    }
    CloseLibrary((APTR)DOSBase);
}

static BOOL initCard(
    struct BoardInfo* board asm("a0"), const char** tool_types asm("a1"), struct NvidiaBase* base asm("a6"))
{
    (void)tool_types;
    struct G84Card* card = findInstance(base, board);
    struct Gm206Card* gm206 = findGm206Board(&base->gm206_boards, board);

    if ((!card && !gm206) || (card && card->initialized) || board->CardData[0]) {
        return FALSE;
    }
    board->CardBase = &base->card;
    board->ExecBase = base->card.ExecBase;
    board->BoardName = gm206 ? (APTR)GM206_BOARD_NAME : (APTR)board_name;
    // Legacy Picasso96 matches saved modes by this value. Keep the temporary
    // identifier used by installed NVIDIA monitor profiles until one is assigned.
    board->BoardType = BT_uaegfx;
    board->GraphicsControllerType = GCT_Unknown;
    board->PaletteChipType = PCT_Unknown;
    board->BitsPerCannon = 8;
    board->Flags &= ~(0xffffUL | BIF_HIRESSPRITE | BIF_SYSTEM2SCREENBLITS | BIF_PALETTESWITCH | BIF_DACSWITCH);
    board->Flags |= BIF_GRANTDIRECTACCESS;
    board->RGBFormats = RGBFF_R5G6B5PC | RGBFF_B8G8R8A8 | (gm206 ? RGBFF_CLUT : 0);
    board->SoftSpriteFlags = board->RGBFormats;
    for (unsigned i = 0; i < MAXMODES; ++i) {
        BOOL supported = (gm206 && i == CHUNKY) || i == HICOLOR || i == TRUEALPHA;

        board->MaxHorValue[i] = board->MaxVerValue[i] = supported ? 4095 : 0;
        board->MaxHorResolution[i] = board->MaxVerResolution[i] = supported ? 2048 : 0;
        board->PixelClockCount[i] = supported ? (gm206 ? gm206ClockCount(gm206) : card->clock_count) : 0;
    }
    board->SetMemoryMode = setMemoryMode;
    board->SetColorArray = setColors;
    board->SetDAC = setDAC;
    board->CalculateBytesPerRow = calculatePitch;
    board->CalculateMemory = calculateMemory;
    board->GetCompatibleFormats = compatibleFormats;
    board->SetClock = setClock;
    if (gm206) {
        return initGm206Card(gm206);
    }
    board->CardData[0] = (ULONG)card;
    board->SetSwitch = setSwitch;
    board->SetGC = setGeometry;
    board->SetPanning = setPanning;
    board->SetDisplay = setDisplay;
    board->ResolvePixelClock = resolveClock;
    board->GetPixelClock = getClock;
    board->WaitVerticalSync = waitSync;
    board->GetVSyncState = syncState;
    startG84Drawing(card);
    card->visible = TRUE;
    publishEdid(card, base->card.ExecBase, board->BoardNum);
    if (board->Flags & BIF_INDISPLAYCHAIN) {
        setSwitch(board, FALSE);
    }
    card->initialized = TRUE;
    return TRUE;
}

static APTR openLib(ULONG version asm("d0"), struct NvidiaBase* base asm("a6"))
{
    (void)version;
    ++base->card.LibBase.lib_OpenCnt;
    base->card.LibBase.lib_Flags &= ~LIBF_DELEXP;
    return base;
}

static BPTR expungeLib(struct NvidiaBase* base asm("a6"))
{
    struct ExecBase* SysBase = base->card.ExecBase;

    base->card.LibBase.lib_Flags |= LIBF_DELEXP;
    if (base->card.LibBase.lib_OpenCnt) {
        return 0;
    }
    while (base->boards.lh_Head->ln_Succ) {
        struct G84Card* card = (APTR)base->boards.lh_Head;
        // P96 retains initialized callbacks and video-memory allocations.
        struct Library* pci = card->pci.library;
        if (card->initialized || !releaseG84(card)) {
            return 0;
        }
        CloseLibrary(pci);
        Remove(&card->node);
        FreeMem(card, sizeof(*card));
    }
    if (!releaseGm206Cards(&base->gm206_boards, SysBase)) {
        return 0;
    }
    BPTR seglist = (ULONG)base->card.SegList;

    Remove(&base->card.LibBase.lib_Node);
    ULONG negative = base->card.LibBase.lib_NegSize;

    FreeMem((UBYTE*)base - negative, negative + base->card.LibBase.lib_PosSize);
    return seglist;
}

static BPTR closeLib(struct NvidiaBase* base asm("a6"))
{
    if (base->card.LibBase.lib_OpenCnt) {
        --base->card.LibBase.lib_OpenCnt;
    }
    return base->card.LibBase.lib_Flags & LIBF_DELEXP ? expungeLib(base) : 0;
}

static ULONG reserved(void)
{
    return 0;
}

static APTR initLib(struct NvidiaBase* base asm("d0"), BPTR seglist asm("a0"), struct ExecBase* SysBase asm("a6"))
{
    base->card.LibBase.lib_Revision = LIBRARY_REVISION;
    base->card.ExecBase = SysBase;
    base->card.SegList = (APTR)seglist;
    base->card.Name = (APTR)board_name;
    base->boards.lh_Head = (APTR)&base->boards.lh_Tail;
    base->boards.lh_TailPred = (APTR)&base->boards.lh_Head;
    base->gm206_boards.lh_Head = (APTR)&base->gm206_boards.lh_Tail;
    base->gm206_boards.lh_TailPred = (APTR)&base->gm206_boards.lh_Head;
    return base;
}

static struct G84Card* renderingCard(struct NvidiaBase* base, const struct RenderInfo* surface)
{
    if (!surface || !surface->Memory) {
        return NULL;
    }

    for (struct Node* node = base->boards.lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct G84Card* card = (APTR)node;
        if (card->initialized && card->drawing && card->triangles &&
            (ULONG)surface->Memory - (ULONG)card->memory < card->board->MemorySize) {
            return card;
        }
    }

    return NULL;
}

static BOOL drawTriangles(const struct G84DrawTarget* target asm("a0"), const struct G84ClipVertex* vertices asm("a1"),
    UWORD count asm("d0"), struct NvidiaBase* base asm("a6"))
{
    struct G84Card* card = target ? renderingCard(base, target->surface) : NULL;
    return card ? drawG84Triangles(card, target, vertices, count) :
        drawGm206Triangles(&base->gm206_boards, target, vertices, count);
}

static struct BoardInfo* drawingBoard(const struct RenderInfo* surface asm("a0"), struct NvidiaBase* base asm("a6"))
{
    struct G84Card* card = renderingCard(base, surface);
    return card ? card->board : gm206DrawingBoard(&base->gm206_boards, surface);
}

static BOOL render(const struct G84RenderCommand* command asm("a0"), struct NvidiaBase* base asm("a6"))
{
    if (!command || !command->state) {
        return FALSE;
    }
    struct G84Card* card = renderingCard(base, command->state->target.surface);
    return card ? renderG84(card, command) : renderGm206(&base->gm206_boards, command, NULL);
}

static ULONG programTarget(const struct RenderInfo* surface asm("a0"), struct NvidiaBase* base asm("a6"))
{
    return programTargetGm206(&base->gm206_boards, surface);
}

static struct NvidiaProgramHandle* createProgram(const struct RenderInfo* surface asm("a0"),
    const void* data asm("a1"), ULONG bytes asm("d0"), struct NvidiaBase* base asm("a6"))
{
    return createGm206Program(&base->gm206_boards, surface, data, bytes);
}

static void deleteProgram(struct NvidiaProgramHandle* program asm("a0"), struct NvidiaBase* base asm("a6"))
{
    deleteGm206Program(&base->gm206_boards, program);
}

static BOOL drawProgram(const struct NvidiaProgramDraw* draw asm("a0"), struct NvidiaBase* base asm("a6"))
{
    return drawGm206Program(&base->gm206_boards, draw, NULL, NULL);
}

static BOOL drawSampledProgram(const struct NvidiaProgramDraw* draw asm("a0"),
    const struct NvidiaProgramSamplers* samplers asm("a1"), struct NvidiaBase* base asm("a6"))
{
    return samplers && drawGm206Program(&base->gm206_boards, draw, samplers, NULL);
}

static BOOL drawStencilProgram(const struct NvidiaProgramDraw* draw asm("a0"),
    const struct NvidiaProgramSamplers* samplers asm("a1"), const struct NvidiaStencilState* stencil asm("a2"),
    struct NvidiaBase* base asm("a6"))
{
    return stencil && drawGm206Program(&base->gm206_boards, draw, samplers, stencil);
}

static BOOL renderStencil(const struct G84RenderCommand* command asm("a0"),
    const struct NvidiaStencilState* stencil asm("a1"), struct NvidiaBase* base asm("a6"))
{
    return command && command->state && stencil && renderGm206(&base->gm206_boards, command, stencil);
}

static const struct NvidiaMipImage* createMipImage(struct BoardInfo* board asm("a0"), UWORD width asm("d0"),
    UWORD height asm("d1"), UWORD levels asm("d2"), struct NvidiaBase* base asm("a6"))
{
    return createGm206MipImage(&base->gm206_boards, board, width, height, levels);
}

static BOOL uploadMipLevel(const struct NvidiaMipImage* image asm("a0"), UWORD level asm("d0"),
    const void* rgba asm("a1"), ULONG pitch asm("d1"), struct NvidiaBase* base asm("a6"))
{
    return uploadGm206MipLevel(&base->gm206_boards, image, level, rgba, pitch);
}

static void deleteMipImage(const struct NvidiaMipImage* image asm("a0"), struct NvidiaBase* base asm("a6"))
{
    deleteGm206MipImage(&base->gm206_boards, image);
}

static LONG drawProgramBatch(const struct NvidiaProgramBatchDraw* draws asm("a0"), ULONG count asm("d0"),
    struct NvidiaBase* base asm("a6"))
{
    return drawGm206ProgramBatch(&base->gm206_boards, draws, count);
}

static struct NvidiaVertexStream* createVertexStream(const struct RenderInfo* surface asm("a0"),
    const FLOAT* attributes asm("a1"), ULONG rows asm("d0"), struct NvidiaBase* base asm("a6"))
{
    return createGm206VertexStream(&base->gm206_boards, surface, attributes, rows);
}

static void deleteVertexStream(const struct NvidiaVertexStream* stream asm("a0"), struct NvidiaBase* base asm("a6"))
{
    deleteGm206VertexStream(&base->gm206_boards, stream);
}

static LONG drawStreamBatch(const struct NvidiaStreamBatchDraw* draws asm("a0"), ULONG count asm("d0"),
    struct NvidiaBase* base asm("a6"))
{
    return drawGm206StreamBatch(&base->gm206_boards, draws, count);
}

static LONG queueStreamBatch(const struct NvidiaStreamBatchDraw* draws asm("a0"), ULONG count asm("d0"),
    struct NvidiaBatchFence* fence asm("a1"), struct NvidiaBase* base asm("a6"))
{
    return queueGm206StreamBatch(&base->gm206_boards, draws, count, fence);
}

static LONG pollFence(const struct NvidiaBatchFence* fence asm("a0"), struct NvidiaBase* base asm("a6"))
{
    return getGm206Fence(&base->gm206_boards, fence, FALSE);
}

static LONG waitFence(const struct NvidiaBatchFence* fence asm("a0"), struct NvidiaBase* base asm("a6"))
{
    return getGm206Fence(&base->gm206_boards, fence, TRUE);
}

static LONG queueClear(const struct G84RenderCommand* clear asm("a0"), const struct NvidiaStencilState* stencil asm("a1"),
    struct NvidiaBatchFence* fence asm("a2"), struct NvidiaBase* base asm("a6"))
{
    return queueGm206Clear(&base->gm206_boards, clear, stencil, fence);
}

static LONG queueRasterBatch(const struct NvidiaStreamBatchDraw* draws asm("a0"), ULONG count asm("d0"),
    const struct NvidiaRasterState* const* raster asm("a2"), struct NvidiaBatchFence* fence asm("a1"),
    struct NvidiaBase* base asm("a6"))
{
    return drawGm206RasterBatch(&base->gm206_boards, draws, count, raster, fence);
}

static LONG collectStatus(struct NvidiaBase* base, APTR device, struct NvidiaDisplayCheck* sample, BOOL check_lut)
{
    struct ExecBase* SysBase = base->card.ExecBase;
    struct NvidiaStatus* status = &sample->status;

    Forbid();
    for (struct Node* node = base->boards.lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct G84Card* card = (APTR)node;

        if (!card->initialized || card->pci.board != device) {
            continue;
        }
        struct BoardInfo* board = card->board;
        const struct ModeInfo* mode = board->ModeInfo;

        status->board = board->BoardNum;
        status->vram_mib = card->vram_mib;
        status->p96_bytes = board->MemorySize;
        status->output = NV_DVI;
        status->active = card->visible && card->clock && (!(board->Flags & BIF_INDISPLAYCHAIN) || board->MoniSwitch);
        status->copy = status->fill = card->drawing && !card->failed;
        status->graphics = card->triangles && !card->failed;
        if (mode && card->clock) {
            status->width = mode->Width;
            status->height = mode->Height;
            status->pixel_hz = card->clock->hz;
        }
        Permit();
        return NV_READY;
    }
    Permit();
    return readGm206Status(&base->gm206_boards, device, sample, check_lut);
}

static LONG readStatus(APTR device asm("a0"), struct NvidiaStatus* status asm("a1"), ULONG bytes asm("d0"),
    struct NvidiaBase* base asm("a6"))
{
    const ULONG original_size = offsetof(struct NvidiaStatus, core_khz);
    if (!device || !status || bytes < original_size) {
        return NV_OFFLINE;
    }

    struct ExecBase* SysBase = base->card.ExecBase;
    struct NvidiaDisplayCheck sample = {.lut_matches = -1};
    const ULONG display_size = offsetof(struct NvidiaDisplayCheck, link);
    BOOL check_lut = bytes >= display_size;
    LONG result = collectStatus(base, device, &sample, check_lut);

    ULONG length = bytes >= sizeof(sample.status) ? sizeof(sample.status) : original_size;
    if (check_lut) {
        const ULONG link_size = offsetof(struct NvidiaDisplayCheck, initial_core_khz);
        length = bytes >= link_size ? link_size : display_size;
        const ULONG fault_size = offsetof(struct NvidiaDisplayCheck, fault) + offsetof(struct NvidiaQueueFault, dataError);
        if (bytes >= fault_size) {
            length = fault_size;
        }
        if (bytes >= offsetof(struct NvidiaDisplayCheck, blits)) {
            length = offsetof(struct NvidiaDisplayCheck, blits);
        }
        if (bytes >= offsetof(struct NvidiaDisplayCheck, boost_core_khz)) {
            length = offsetof(struct NvidiaDisplayCheck, boost_core_khz);
        }
        if (bytes >= offsetof(struct NvidiaDisplayCheck, requested_uv)) {
            length = offsetof(struct NvidiaDisplayCheck, requested_uv);
        }
        if (bytes >= offsetof(struct NvidiaDisplayCheck, speedo)) {
            length = offsetof(struct NvidiaDisplayCheck, speedo);
        }
        if (bytes >= offsetof(struct NvidiaDisplayCheck, state_curve_uv)) {
            length = offsetof(struct NvidiaDisplayCheck, state_curve_uv);
        }
        if (bytes >= offsetof(struct NvidiaDisplayCheck, rated_floor_uv)) {
            length = offsetof(struct NvidiaDisplayCheck, rated_floor_uv);
        }
        if (bytes >= offsetof(struct NvidiaDisplayCheck, boost_floor_uv)) {
            length = offsetof(struct NvidiaDisplayCheck, boost_floor_uv);
        }
        if (bytes >= offsetof(struct NvidiaDisplayCheck, rated_pll_khz)) {
            length = offsetof(struct NvidiaDisplayCheck, rated_pll_khz);
        }
        if (bytes >= sizeof(sample)) {
            length = sizeof(sample);
        }
    }
    CopyMem(&sample, status, length);
    return result;
}

static const APTR functions[] = {
    openLib, closeLib, expungeLib, reserved, findCard, initCard, drawTriangles, drawingBoard, render,
    programTarget, createProgram, deleteProgram, drawProgram, drawSampledProgram, drawStencilProgram, renderStencil,
    createMipImage, uploadMipLevel, deleteMipImage, drawProgramBatch, createVertexStream, deleteVertexStream,
    drawStreamBatch, queueStreamBatch, pollFence, waitFence, queueClear, queueRasterBatch, readStatus, (APTR)-1
};
_Static_assert((sizeof(functions) / sizeof(*functions) - 1) * 6 == NV_STATUS_OFFSET, "Check nvidia_lib.sfd");
_Static_assert(LIBRARY_REVISION >= NV_STATUS_REVISION, "Update the NvidiaControl version check");
static const ULONG init_table[] = {sizeof(struct NvidiaBase), (ULONG)functions, 0, (ULONG)initLib};
