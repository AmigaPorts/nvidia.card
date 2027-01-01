/* SPDX-License-Identifier: MPL-2.0 */
/* Adapted from AmigaPorts/virtiogfx.card d7c413097e5f402866437ee1891c565dbf0d617d
 * src/os4/resident.c (MPL-2.0). See LICENSE. */
#include "os4/board.h"
#include <interfaces/nvidia.h>
#include <stddef.h>

#include <dos/dos.h>
#include <graphics/displayinfo.h>
#include <interfaces/exec.h>
#include <interfaces/graphics.h>

static const char name[] = LIBRARY_NAME;
static const char id[] = VERSION_STRING;

struct NvidiaBase {
    struct Library library;
    struct ExecBase* sys;
    struct NvidiaBoard card;
};

static ULONG obtain(struct Interface* self)
{
    return __atomic_fetch_add(&self->Data.RefCount, 1, __ATOMIC_RELAXED);
}

static ULONG release(struct Interface* self)
{
    return __atomic_fetch_sub(&self->Data.RefCount, 1, __ATOMIC_RELAXED);
}

static struct Library* openLibrary(struct LibraryManagerInterface* self, ULONG version)
{
    struct Library* library = self->Data.LibBase;
    if (version > library->lib_Version) {
        return NULL;
    }

    ++library->lib_OpenCnt;
    library->lib_Flags &= ~LIBF_DELEXP;
    return library;
}

static APTR expungeLibrary(struct LibraryManagerInterface* self)
{
    struct NvidiaBase* base = (struct NvidiaBase*)self->Data.LibBase;

    // Kickstart owns the module. RTG retains the board callbacks and DMA
    // memory even after closing the library.
    if (!base->library.lib_OpenCnt && !base->card.info && base->card.bus.library) {
        closeNvidiaDisplay(&base->card);
    }
    return NULL;
}

static APTR closeLibrary(struct LibraryManagerInterface* self)
{
    struct Library* library = self->Data.LibBase;
    if (library->lib_OpenCnt && !--library->lib_OpenCnt) {
        return expungeLibrary(self);
    }
    return NULL;
}

static BOOL findCard(struct Interface* self, struct BoardInfo* board)
{
    struct NvidiaBase* base = (struct NvidiaBase*)self->Data.LibBase;
    struct NvidiaBoard* card = &base->card;
    struct ExecIFace* exec = (struct ExecIFace*)base->sys->MainInterface;

    if (!board || card->info || !openNvidiaDisplay(card, exec)) {
        return FALSE;
    }

    card->info = board;
    board->RegisterBase = card->bus.bars[0].address;
    board->MemoryBase = card->bus.bars[1].address + card->channel.pixels;
    board->MemorySize = card->channel.pixel_bytes;
    board->MemorySpaceBase = board->MemoryBase;
    board->MemorySpaceSize = board->MemorySize;
    return TRUE;
}

static ULONG displayFamily(struct ExecIFace* exec)
{
    ULONG result = INVALID_ID;
    struct Library* library = exec->OpenLibrary("graphics.library", 53);
    if (!library) {
        return INVALID_ID;
    }

    struct GraphicsIFace* graphics = (struct GraphicsIFace*)exec->GetInterface(library, "main", 1, NULL);
    if (graphics) {
        for (ULONG family = 0x50000000; family <= 0x60000000 - NVIDIA_MAX_MODES * 0x10000; family += 0x10000) {
            ULONG mode = INVALID_ID;
            do {
                mode = graphics->NextDisplayInfo(mode);
            } while (mode != INVALID_ID && (mode < family || mode >= family + NVIDIA_MAX_MODES * 0x10000));

            if (mode == INVALID_ID) {
                result = family | 0x1000;
                break;
            }
            family = mode & 0xffff0000;
        }
        exec->DropInterface((struct Interface*)graphics);
    }
    exec->CloseLibrary(library);
    return result;
}

static BOOL initCard(struct Interface* self, struct BoardInfo* board, STRPTR* toolTypes)
{
    (void)toolTypes;
    struct NvidiaBase* base = (struct NvidiaBase*)self->Data.LibBase;
    struct NvidiaBoard* card = &base->card;

    if (!board || board != card->info || card->initialized) {
        return FALSE;
    }

    if (!initNvidiaBoard(card, displayFamily(card->bus.exec))) {
        card->info = NULL;
        closeNvidiaDisplay(card);
        return FALSE;
    }
    board->CardBase = &base->library;
    board->ExecBase = base->sys;
    return TRUE;
}

static const APTR managerMethods[] = {
    obtain, release, NULL, NULL, openLibrary, closeLibrary, expungeLibrary, NULL, (APTR)-1
};

static const APTR cardMethods[] = {obtain, release, NULL, NULL, findCard, initCard, (APTR)-1};
_Static_assert(sizeof(cardMethods) - sizeof(APTR) == sizeof(struct NvidiaIFace) - offsetof(struct NvidiaIFace, Obtain),
    "Card interface must match the native SFD");

static const struct TagItem managerTags[] = {
    {MIT_Name, (ULONG)"__library"},
    {MIT_VectorTable, (ULONG)managerMethods},
    {MIT_Version, 1},
    {TAG_DONE, 0}
};

static const struct TagItem cardTags[] = {
    {MIT_Name, (ULONG)"main"},
    {MIT_VectorTable, (ULONG)cardMethods},
    {MIT_Version, 1},
    {TAG_DONE, 0}
};

static const struct TagItem* const interfaces[] = {managerTags, cardTags, NULL};

static const struct TagItem libraryTags[] = {
    {CLT_DataSize, sizeof(struct NvidiaBase)},
    {CLT_Interfaces, (ULONG)interfaces},
    {CLT_NoLegacyIFace, TRUE},
    {TAG_DONE, 0}
};

static APTR init(APTR unused, BPTR seglist, struct ExecBase* sys)
{
    (void)unused;
    (void)seglist;
    struct ExecIFace* exec = (struct ExecIFace*)sys->MainInterface;
    struct Library* library = exec->CreateLibrary(libraryTags);
    if (library) {
        struct NvidiaBase* base = (struct NvidiaBase*)library;
        base->sys = sys;
        library->lib_Node.ln_Type = NT_LIBRARY;
        library->lib_Node.ln_Name = (STRPTR)name;
        library->lib_Version = LIBRARY_VERSION;
        library->lib_Revision = LIBRARY_REVISION;
        library->lib_IdString = (STRPTR)id;
        exec->AddLibrary(library);
    }

    return library;
}

const struct Resident nvidiaCard __attribute__((used)) = {RTC_MATCHWORD, (struct Resident*)&nvidiaCard,
    (APTR)(&nvidiaCard + 1), RTF_NATIVE | RTF_COLDSTART, LIBRARY_VERSION, NT_LIBRARY, 0,
    (STRPTR)name, (STRPTR)id, (APTR)init};
