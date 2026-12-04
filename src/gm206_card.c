/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_card.h"
#include "gm206_program_layout.h"
#include <nvidia/programmable.h>
#include <nvidia/program.h>
#include "gm206_channel.h"
#include "gm206_acr.h"
#include "gm206_3d.h"
#include "gm206_ce.h"
#include "gm206_gr.h"
#include "gm206_output.h"
#include "gm206_post.h"
#include "gm206_vram.h"
#include "nvidia_timer.h"
#include "pci.h"

#include <boardinfo.h>
#include <nvidia/draw.h>
#include <dos/var.h>
#include <dos/dosextens.h>
#include <exec/memory.h>
#include <graphics/rastport.h>
#include <exec/semaphores.h>
#include <libraries/pcitags.h>

#define __NOLIBBASE__
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/pcie.h>
#include <proto/timer.h>

// GPU addresses remain in private channel scratch. Vertex pages can instead
// reference owned PCI DMA RAM, avoiding per-word PCI writes through BAR1.
enum {
    CLIP_PROGRAM = 0, TEXTURE_PROGRAM = 0x800,
    IMAGE_DESCRIPTORS = 0x1000, SAMPLER_DESCRIPTORS = 0x1200,
    TEXTURE_HANDLES = 0x1400,
    PROGRAM_IMAGES = 0x1000, PROGRAM_SAMPLERS = 0x1400,
    VERTEX_HANDLES = 0x1800, FRAGMENT_HANDLES = 0x1900, VERTEX_DATA = 0x2000,
    VERIFY_SURFACE = 0x30000,
    // Leave the page containing the verification surface's leading guard in VRAM.
    VERTEX_BYTES = (VERIFY_SURFACE - sizeof(uint32_t) - VERTEX_DATA) & ~4095u,
    FIXED_VERTEX_BYTES = (NVIDIA_TRIANGLE_BATCH_MAX * 36 + 4095) & ~4095u
};

_Static_assert(FIXED_VERTEX_BYTES <= VERTEX_BYTES, "Fixed-function vertices must fit in the stream");

struct NvidiaProgramHandle {
    struct NvidiaProgramHandle* next;
    APTR storage;
    uint32_t base, uniform[2], uniform_bytes[2], registers[2];
    UBYTE sampler_count[2];
    UBYTE attribute_words[16], attribute_offset[17];
    struct Gm206ProgramLayout layout;
};

struct Gm206MipImage {
    struct NvidiaMipImage view;
    struct Gm206MipImage* next;
    struct Gm206MipLayout layout;
    APTR storage;
    uint64_t address;
    unsigned uploaded;
};

struct NvidiaVertexStream {
    struct NvidiaVertexStream* next;
    APTR storage;
    uint32_t address;
    ULONG rows;
};

enum { ASYNC_SLOTS = 8 };

struct AsyncSlot {
    struct Gm206PacketSlot packet;
    ULONG used;
};

struct AsyncRing {
    struct AsyncSlot slots[ASYNC_SLOTS];
    UBYTE* allocation;
    UBYTE* data;
    uint64_t va, issued, completed, p96_ticket;
    unsigned head, count;
    BOOL failed, disabled, p96_pending;
};

struct ProgramBatch {
    UBYTE* data;
    ULONG bytes;
    uint64_t va;
    struct Gm206DrawBatch push;
    const struct NvidiaProgramBatchDraw* member;
    const struct NvidiaVertexInput* inputs;
    const struct NvidiaRasterState* raster;
    UWORD bound_streams;
    ULONG used;
};

struct Gm206Card {
    struct Node node;
    struct ExecBase* exec;
    struct BoardInfo* board;
    struct NvidiaPci pci;
    struct NvidiaTimer timer;
    struct Gm206Channel channel;
    struct Gm206Memory memory;
    struct Gm206Fifo fifo;
    struct Gm206Ce ce;
    struct Gm206Acr acr;
    struct Gm206Gr gr;
    struct Gm206GrContext gr_context;
    struct Gm206Queue gr_queue;
    struct Gm206GrConfig gr_config;
    struct Gm206Preos preos;
    struct Gm206VramRange ce_range, acr_range, gr_range;
    struct Gm206AcrSize acr_size;
    struct Gm206Blob gr_files[GM206_GR_FILE_COUNT];
    struct SignalSemaphore engine_lock;
    struct AsyncRing async;
    struct NvidiaProgramHandle* programs;
    struct Gm206MipImage* mip_images;
    struct NvidiaVertexStream* vertex_streams[64];
    // Shader binding, 16 attributes, and up to 16 independent stream bindings.
    uint32_t stream_words[96 + 17 + 16 * 7];
    struct NvidiaSampler2D sampler_views[32];
    uint32_t valid_samplers;
    uint32_t userd;
    BOOL ce_ready, fill_ready, gr_ready, overlap_ready, mono_ready, invert_ready, gr_config_valid;
    struct Gm206Output output;
    struct Gm206DisplayDirectory directory;
    struct NvidiaMode mode;
    struct Gm206Surface surface;
    struct Gm206Rect viewport;
    struct Gm206PixelClock* clocks;
    unsigned clock_count;
    UBYTE* bios;
    UBYTE* edid;
    unsigned edid_size;
    UBYTE* bar1;
    unsigned bar1_size;
    UBYTE* vertex_allocation;
    ULONG* vertex_data;
    ULONG vertex_bytes;
    uint32_t batch_words[GM206_GR_PUSH_WORDS];
    BOOL enabled_master;
    __typeof__(((struct BoardInfo*)0)->AllocCardMem) allocate;
    __typeof__(((struct BoardInfo*)0)->AllocCardMemAbs) allocate_abs;
    BOOL initialized, selected, visible;
};

_Static_assert(sizeof(GM206_BOARD_NAME) + sizeof("65535-P96Mode") - 1 <= sizeof(((struct LibResolution*)0)->Name),
    "Picasso96 preview name must fit the resolution record");

static uint32_t readVram(void* context, uint32_t offset)
{
    struct Gm206Card* card = context;
    struct Library* PCIEBase = card->pci.library;
    return pci_inl(card->bar1 + offset);
}

static void writeVram(void* context, uint32_t offset, uint32_t value)
{
    struct Gm206Card* card = context;
    struct Library* PCIEBase = card->pci.library;
    pci_outl(value, card->bar1 + offset);
}

static BOOL mapAperture(struct Gm206Card* card)
{
    struct Library* PCIEBase = card->pci.library;
    ULONG address = 0, size = 0, flags = 0;
    struct TagItem attrs[] = {{PRM_MemoryAddr1, (ULONG)&address}, {PRM_MemorySize1, (ULONG)&size},
        {PRM_MemoryFlags1, (ULONG)&flags}, {TAG_DONE, 0}};

    if (GetBoardAttrsA(card->pci.board, attrs) != 3 || !address || !size || (flags & 1) ||
        size - 1 > ~address || card->output.display.registers.read32(&card->pci, 0x1704) != 0) {
        return FALSE;
    }
    APTR physical = pci_logic_to_physic_addr((APTR)address, card->pci.board);
    if (!physical) {
        return FALSE;
    }
    card->bar1_size = size;
    card->bar1 = ObtainPCIRegion(card->pci.board, (ULONG)physical, size);
    return card->bar1 == (UBYTE*)address;
}

static void freeGrFiles(struct Gm206Card* card)
{
    struct ExecBase* SysBase = card->exec;
    for (unsigned i = 0; i < GM206_GR_FILE_COUNT; ++i) {
        FreeVec((APTR)card->gr_files[i].bytes);
        card->gr_files[i] = (struct Gm206Blob){0};
    }
}

static void readGrFiles(struct Gm206Card* card)
{
    struct ExecBase* SysBase = card->exec;
    if (SysBase->ThisTask->tc_Node.ln_Type != NT_PROCESS) {
        return;
    }
    struct DosLibrary* DOSBase = (APTR)OpenLibrary("dos.library", 37);
    if (!DOSBase) {
        return;
    }

    for (unsigned i = 0; i < GM206_GR_FILE_COUNT; ++i) {
        char path[96] = "DEVS:Firmware/nvidia/gm206";
        if (!AddPart(path, (STRPTR)gm206GrFileNames[i], sizeof(path))) {
            break;
        }
        BPTR file = Open(path, MODE_OLDFILE);
        if (!file) {
            break;
        }
        LONG bytes = Seek(file, 0, OFFSET_END) < 0 ? -1 : Seek(file, 0, OFFSET_BEGINNING);
        UBYTE* data = bytes > 0 ? AllocVec(bytes, MEMF_PUBLIC) : NULL;
        BOOL ok = data && Read(file, data, bytes) == bytes;
        Close(file);
        if (!ok) {
            FreeVec(data);
            break;
        }
        card->gr_files[i] = (struct Gm206Blob){data, bytes};
    }
    CloseLibrary((APTR)DOSBase);
    if (!sizeGm206Acr(card->gr_files, &card->acr_size)) {
        freeGrFiles(card);
    }
}

static void reserveEngines(struct Gm206Card* card, struct Gm206VramRange* display)
{
    struct Gm206CeRoute route;
    uint32_t ce = findGm206Ce(&card->output.display.registers, &route) ? sizeGm206Ce(card->bar1_size) : 0;
    uint32_t acr = card->acr_size.vram;
    if (!ce && !acr) {
        return;
    }
    uint64_t bytes = (uint64_t)ce + acr + 4096;
    if (bytes >= display->size) {
        return;
    }

    // P96 and its display DMA object both end before this reservation.
    // The WPR comes first because it has the strongest alignment.
    uint64_t first = display->start + display->size - bytes;
    first &= ~(uint64_t)(acr ? GM206_WPR_ALIGNMENT - 1 : 4095);
    if (first < display->start + 2 * 65536 + 2 * 4096) {
        return;
    }
    display->size = first - display->start;
    card->acr_range = (struct Gm206VramRange){first, acr};
    card->ce_range = (struct Gm206VramRange){first + acr, ce};
    card->userd = first + acr + ce;
}

static BOOL completeGraphics(struct Gm206Card* card, enum Gm206Submit status);
static enum Gm206Submit submitP96Graphics(struct Gm206Card* card, uint32_t* packet, unsigned count, BOOL* queued);

static enum Gm206Submit submitGraphics2d(struct Gm206Card* card, uint32_t* packet, unsigned count)
{
    // Finish the 902D work before the B197 subchannel releases the queue fence.
    struct Gm206Queue* queue = &card->gr_queue;
    uint32_t seq = nextGm206Sequence(queue);
    packet[count++] = 0x20010000 | (GM206_2D_SUBCHANNEL << 13) | (0x110 >> 2);
    packet[count++] = 0;
    packet[count++] = 0x20040000 | (0x1b00 >> 2);
    packet[count++] = queue->fence_va >> 32;
    packet[count++] = queue->fence_va;
    packet[count++] = seq;
    packet[count++] = 0x1000f010;

    enum Gm206Submit result = submitGm206Queue(queue, packet, count, seq);
    return completeGraphics(card, result) ? GM206_COMPLETED : result;
}

static enum Gm206Submit copyOverlap(struct Gm206Card* card, const struct Gm206Surface* src,
    const struct Gm206Surface* dst, struct Gm206Rect rect, unsigned dx, unsigned dy, bool initialize)
{
    uint32_t packet[GM206_2D_INIT_WORDS + GM206_2D_COPY_WORDS + 7];
    unsigned count = 0;
    if (initialize) {
        if (!encodeGm2062dInit(packet, GM206_2D_INIT_WORDS)) {
            return GM206_NOT_SUBMITTED;
        }
        count = GM206_2D_INIT_WORDS;
    }
    if (!encodeGm206Copy(src, dst, rect, dx, dy, packet + count, GM206_2D_COPY_WORDS)) {
        return GM206_NOT_SUBMITTED;
    }
    count += GM206_2D_COPY_WORDS;

    return submitGraphics2d(card, packet, count);
}

static BOOL verifyGraphics(struct Gm206Card* card)
{
    enum { OFFSET = VERIFY_SURFACE, WIDTH = 64, HEIGHT = 8, PITCH = WIDTH * 4, BYTES = PITCH * HEIGHT };
    struct Gm206GrContext* ctx = &card->gr_context;
    uint32_t first = ctx->scratch + OFFSET;
    const uint32_t guard = 0x4ab60d92;
    for (unsigned i = 0; i < BYTES + 8; i += 4) {
        writeVram(card, first - 4 + i, guard);
    }

    struct Gm206Surface surface = {ctx->scratch_va + OFFSET, BYTES, PITCH, WIDTH, HEIGHT, GM206_A8R8G8B8};
    struct Gm206Rect rect = {2, 3, 3, 2};
    static const uint32_t color[] = {0x3f800000, 0, 0x3f800000, 0x3f800000};
    uint32_t packet[64];
    uint32_t seq = nextGm206Sequence(&card->gr_queue);
    size_t n = encodeGm206GrClear(&surface, rect, color, card->gr_queue.fence_va, seq, packet, 64);
    if (!n || submitGm206Queue(&card->gr_queue, packet, n, seq) != GM206_COMPLETED) {
        return FALSE;
    }

    for (unsigned i = 0; i < WIDTH * HEIGHT; ++i) {
        unsigned x = i % WIDTH, y = i / WIDTH;
        uint32_t want = x >= 2 && x < 5 && y >= 3 && y < 5 ? 0xffff00ff : guard;
        if (readVram(card, first + i * 4) != want) {
            return FALSE;
        }
    }
    return readVram(card, first - 4) == guard && readVram(card, first + BYTES) == guard;
}

static UBYTE* allocateVertexStream(struct Gm206Card* card, ULONG capacity, ULONG* bus_address, UBYTE** backing)
{
    struct Library* PCIEBase = card->pci.library;
    struct ExecBase* SysBase = card->exec;
    ULONG allocation_bytes = capacity + 4095;
    UBYTE* allocation = AllocateDMAMemoryForBoard(card->pci.board, allocation_bytes, 0);
    if (!allocation) {
        return NULL;
    }

    ULONG bus = (ULONG)pci_logic_to_physic_addr(allocation, card->pci.board);
    ULONG adjustment = (0UL - bus) & 4095;
    UBYTE* data = allocation + adjustment;
    BOOL valid = bus && allocation_bytes - 1 <= ~bus && !((ULONG)data & 3);
    bus += adjustment;

    // The classic API exposes 32-bit bus addresses. Check both directions
    // throughout the allocation; never reinterpret an untranslated pointer
    // or a truncated high bus address as a DMA destination.
    for (ULONG offset = 0; valid && offset < capacity; offset += 4096) {
        valid = (ULONG)pci_logic_to_physic_addr(data + offset, card->pci.board) == bus + offset &&
            pci_physic_to_logic_addr((APTR)(bus + offset), card->pci.board) == data + offset &&
            (ULONG)pci_logic_to_physic_addr(data + offset + 4095, card->pci.board) == bus + offset + 4095;
    }

    ULONG bytes = capacity;
    if (valid) {
        CachePreDMA(data, &bytes, DMA_ReadFromRAM);
        CachePostDMA(data, &bytes, DMA_ReadFromRAM);
        valid = bytes == capacity;
    }
    if (!valid) {
        ReleaseDMAMemoryForBoard(card->pci.board, allocation, allocation_bytes);
        return NULL;
    }

    *backing = allocation;
    *bus_address = bus;
    return data;
}

static ULONG asyncPacketOffset(const struct Gm206Card* card, unsigned slot)
{
    return (ULONG)(card->gr_context.entries_va - card->gr_context.scratch_va) -
        (ASYNC_SLOTS - slot) * GM206_GR_PUSH_WORDS * sizeof(uint32_t);
}

static BOOL prepareAsync(struct Gm206Card* card)
{
    struct AsyncRing* ring = &card->async;
    if (ring->data || ring->disabled) {
        return ring->data != NULL;
    }

    ring->disabled = TRUE;
    if (card->gr_context.entries_va - card->gr_context.scratch_va <
        VERIFY_SURFACE + 4096 + ASYNC_SLOTS * GM206_GR_PUSH_WORDS * sizeof(uint32_t)) {
        return FALSE;
    }

    ULONG bus;
    ULONG bytes = ASYNC_SLOTS * VERTEX_BYTES;
    UBYTE* data = allocateVertexStream(card, bytes, &bus, &ring->allocation);
    if (!data) {
        return FALSE;
    }

    ring->va = card->gr_context.entries_va + (2 + GM206_GR_PUSH_PAGES) * 4096;
    if (!mapGm206EmptySystemMemory(&card->memory, &card->gr_context.vm, ring->va, bus, bytes) ||
        !flushGm206Vm(&card->output.display, &card->gr_context.vm)) {
        // A failed invalidate cannot rule out a live PTE. Keep this allocation
        // through complete channel teardown, as for the original DMA stream.
        return FALSE;
    }

    ring->data = data;
    ring->disabled = FALSE;
    return TRUE;
}

static uint32_t asyncFenceOffset(unsigned slot)
{
    // B197 reports require 16-byte alignment.
    return (slot + 1) * 16;
}

static void releaseAsyncHead(struct Gm206Card* card)
{
    struct ExecBase* SysBase = card->exec;
    struct AsyncRing* ring = &card->async;
    struct AsyncSlot* slot = &ring->slots[ring->head];
    if (slot->used) {
        CachePostDMA(ring->data + ring->head * VERTEX_BYTES, &slot->used, DMA_ReadFromRAM);
    }
    ring->head = (ring->head + 1) % ASYNC_SLOTS;
    --ring->count;
}

static void reapAsync(struct Gm206Card* card)
{
    struct AsyncRing* ring = &card->async;
    while (ring->count) {
        struct AsyncSlot* slot = &ring->slots[ring->head];
        uint32_t fence = card->gr_queue.fence + asyncFenceOffset(ring->head);
        if (!completedGm206Packet(&card->gr_queue, &slot->packet, fence)) {
            break;
        }
        ++ring->completed;
        releaseAsyncHead(card);
    }
    if (ring->p96_pending && ring->p96_ticket <= ring->completed) {
        ring->p96_pending = FALSE;
    }
}

static LONG waitAsync(struct Gm206Card* card, uint64_t ticket)
{
    struct AsyncRing* ring = &card->async;
    if (ticket > ring->issued) {
        return NVIDIA_FENCE_FAILED;
    }

    ULONG elapsed = 0;
    while (ticket > ring->completed && !ring->failed) {
        reapAsync(card);
        if (ticket <= ring->completed) {
            break;
        }
        if (elapsed >= 2000000 && abortGm206GrQueue(&card->gr_queue)) {
            card->gr_ready = FALSE;
            ring->failed = TRUE;
            ring->p96_pending = FALSE;
            while (ring->count) {
                releaseAsyncHead(card);
            }
            break;
        }
        card->output.display.delay(card->output.display.timer, 20);
        if (elapsed < 2000000) {
            elapsed += 20;
        }
    }
    return ticket <= ring->completed ? NVIDIA_FENCE_COMPLETE : NVIDIA_FENCE_FAILED;
}

static BOOL finishDrawing(struct Gm206Card* card, enum Gm206Submit result);

static void waitCopyEngine(struct Gm206Card* card)
{
    if (card->ce.count || card->ce.queue.pending) {
        finishDrawing(card, GM206_IN_FLIGHT);
    }
}

static void waitBlitter(struct BoardInfo* board asm("a0"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    struct ExecBase* SysBase = card->exec;

    if (!card->ce.count && !card->ce.queue.pending && !card->async.p96_pending) {
        return;
    }
    ObtainSemaphore(&card->engine_lock);
    waitCopyEngine(card);
    if (card->async.p96_pending) {
        waitAsync(card, card->async.p96_ticket);
    }
    ReleaseSemaphore(&card->engine_lock);
}

static void lockSynchronous(struct Gm206Card* card)
{
    struct ExecBase* SysBase = card->exec;
    ObtainSemaphore(&card->engine_lock);
    waitCopyEngine(card);
    if (card->async.count) {
        waitAsync(card, card->async.issued);
    }
}

static void setFence(struct NvidiaBatchFence* fence, struct Gm206Card* card, uint64_t ticket)
{
    fence->board = card->board;
    fence->high = ticket >> 32;
    fence->low = (ULONG)ticket;
}

LONG getGm206Fence(struct List* boards, const struct NvidiaBatchFence* fence, BOOL wait)
{
    struct Gm206Card* card = fence ? findGm206Board(boards, fence->board) : NULL;
    if (!card) {
        return NVIDIA_FENCE_FAILED;
    }

    struct ExecBase* SysBase = card->exec;
    if (wait) {
        ObtainSemaphore(&card->engine_lock);
    } else if (!AttemptSemaphore(&card->engine_lock)) {
        return NVIDIA_FENCE_PENDING;
    }

    uint64_t ticket = ((uint64_t)fence->high << 32) | fence->low;
    LONG result;
    if (wait) {
        result = waitAsync(card, ticket);
    } else {
        reapAsync(card);
        result = ticket <= card->async.completed ? NVIDIA_FENCE_COMPLETE :
            ticket > card->async.issued || card->async.failed ? NVIDIA_FENCE_FAILED : NVIDIA_FENCE_PENDING;
    }
    ReleaseSemaphore(&card->engine_lock);
    return result;
}

static BOOL prepareVertexStream(struct Gm206Card* card)
{
    struct Library* PCIEBase = card->pci.library;
    ULONG bus;
    ULONG capacity = VERTEX_BYTES;
    UBYTE* data = allocateVertexStream(card, capacity, &bus, &card->vertex_allocation);
    if (!data) {
        capacity = FIXED_VERTEX_BYTES;
        data = allocateVertexStream(card, capacity, &bus, &card->vertex_allocation);
    }
    if (!data) {
        // Retain the existing VRAM upload path if PCI DMA RAM is unavailable.
        return TRUE;
    }

    card->vertex_bytes = capacity;
    UWORD command = pci_read_config_word(4, card->pci.board);
    if (command == 0xffff) {
        return FALSE;
    }
    card->enabled_master = !(command & 4);
    if (!pci_set_master(card->pci.board) ||
        ((command = pci_read_config_word(4, card->pci.board)) == 0xffff) || !(command & 4)) {
        return FALSE;
    }

    struct Gm206GrContext* ctx = &card->gr_context;
    if (!mapGm206SystemMemory(&card->memory, &ctx->vm, ctx->scratch_va + VERTEX_DATA, bus, card->vertex_bytes) ||
        !flushGm206Vm(&card->output.display, &ctx->vm)) {
        // Keep the DMA allocation pinned on a failed invalidate. Release only
        // after the channel and engines have been quiesced by releaseCard.
        return FALSE;
    }

    card->vertex_data = (ULONG*)data;
    // Install optional asynchronous pages while the GR address space is inactive.
    prepareAsync(card);
    return TRUE;
}

static BOOL verifyOverlap(struct Gm206Card* card)
{
    enum { OFFSET = VERIFY_SURFACE, WIDTH = 64, HEIGHT = 8, PITCH = WIDTH * 4, BYTES = PITCH * HEIGHT };
    struct Gm206GrContext* ctx = &card->gr_context;
    struct Gm206Surface surface = {ctx->scratch_va + OFFSET, BYTES, PITCH, WIDTH, HEIGHT, GM206_A8R8G8B8};
    struct Gm206Rect rect = {1, 2, 5, 4};
    uint32_t first = ctx->scratch + OFFSET;
    for (unsigned y = 0; y < HEIGHT; ++y) {
        for (unsigned x = 0; x < 8; ++x) {
            writeVram(card, first + y * PITCH + x * 4, 0x4ab60000 | (y * 8 + x));
        }
    }
    if (copyOverlap(card, &surface, &surface, rect, 2, 3, true) != GM206_COMPLETED) {
        return FALSE;
    }

    for (unsigned y = 0; y < HEIGHT; ++y) {
        for (unsigned x = 0; x < 8; ++x) {
            unsigned pixel = y * 8 + x;
            if (x >= 2 && x < 7 && y >= 3 && y < 7) {
                pixel -= 9;
            }
            if (readVram(card, first + y * PITCH + x * 4) != (0x4ab60000 | pixel)) {
                return FALSE;
            }
        }
    }
    return TRUE;
}

static BOOL verifyMonoTemplate(struct Gm206Card* card)
{
    enum { WIDTH = 64, HEIGHT = 8, PITCH = WIDTH * 4, BYTES = PITCH * HEIGHT };
    struct Gm206GrContext* ctx = &card->gr_context;
    uint32_t first = ctx->scratch + VERIFY_SURFACE;
    struct Gm206Surface surface = {ctx->scratch_va + VERIFY_SURFACE, BYTES, PITCH,
        WIDTH, HEIGHT, GM206_A8R8G8B8};
    struct Gm206Rect rect = {3, 1, 39, 3};
    static const uint8_t pattern[] = {
        0x65, 0x47, 0x2d, 0x91, 0x72, 0x61,
        0x07, 0xfb, 0xe9, 0x52, 0xa2, 0xba,
        0x8e, 0x20, 0x74, 0x4d, 0x3f, 0x25
    };
    const uint32_t untouched = 0x827a54fc;
    const uint32_t back = 0xff532a15, fore = 0xffae9733;
    struct Gm206MonoTemplate mono = {
        .bits = pattern, .pitch = 6, .bit_offset = 5,
        .foreground = __builtin_bswap32(fore), .background = __builtin_bswap32(back)
    };

    for (unsigned opaque = 0; opaque < 2; ++opaque) {
        mono.opaque = opaque;
        for (unsigned offset = 0; offset < BYTES + 8; offset += 4) {
            writeVram(card, first - 4 + offset, untouched);
        }
        uint32_t packet[64];
        size_t used = encodeGm206Mono(&surface, rect, &mono, packet, 64 - 7);
        enum Gm206Submit result = used ? submitGraphics2d(card, packet, used) : GM206_NOT_SUBMITTED;
        if (result != GM206_COMPLETED) {
            return FALSE;
        }
        for (unsigned y = 0; y < HEIGHT; ++y) {
            for (unsigned x = 0; x < WIDTH; ++x) {
                uint32_t want = untouched;
                if (y >= rect.y && y < rect.y + rect.height && x >= rect.x && x < rect.x + rect.width) {
                    unsigned bit = x - rect.x + mono.bit_offset;
                    uint8_t byte = pattern[(y - rect.y) * mono.pitch + bit / 8];
                    want = byte & (0x80 >> (bit & 7)) ? fore : opaque ? back : untouched;
                }
                if (readVram(card, first + y * PITCH + 4 * x) != want) {
                    return FALSE;
                }
            }
        }
        if (readVram(card, first - 4) != untouched || readVram(card, first + BYTES) != untouched) {
            return FALSE;
        }
    }
    return TRUE;
}

static BOOL verifyInvert(struct Gm206Card* card)
{
    enum { WIDTH = 64, HEIGHT = 8, PITCH = WIDTH * 4, BYTES = PITCH * HEIGHT };
    const struct Gm206GrContext* ctx = &card->gr_context;
    const uint32_t first = ctx->scratch + VERIFY_SURFACE;
    const struct Gm206Rect rect = {3, 1, 39, 3};
    const struct Gm206Surface surface = {ctx->scratch_va + VERIFY_SURFACE, BYTES, PITCH,
        WIDTH, HEIGHT, GM206_A8R8G8B8};
    const uint32_t pattern = 0x827a54fc;
    uint32_t packet[GM206_2D_INVERT_WORDS + 7];

    for (unsigned offset = 0; offset < BYTES + 8; offset += 4) {
        writeVram(card, first - 4 + offset, pattern);
    }
    if (!encodeGm206Invert(&surface, rect, packet, GM206_2D_INVERT_WORDS) ||
        submitGraphics2d(card, packet, GM206_2D_INVERT_WORDS) != GM206_COMPLETED) {
        return FALSE;
    }

    for (unsigned y = 0; y < HEIGHT; ++y) {
        for (unsigned x = 0; x < WIDTH; ++x) {
            bool inside = x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
            if (readVram(card, first + y * PITCH + 4 * x) != (inside ? pattern ^ 0x00ffffff : pattern)) {
                return FALSE;
            }
        }
    }
    return readVram(card, first - 4) == pattern && readVram(card, first + BYTES) == pattern;
}

static void openEngines(struct Gm206Card* card)
{
    struct Gm206HdmiIo* io = &card->output.display;
    if (card->userd && openGm206Fifo(&card->fifo, io, &card->memory, card->userd) && card->ce_range.size) {
        struct Gm206VramRange pixels = {card->channel.pixels, card->channel.pixel_bytes};
        card->ce_ready = openGm206Ce(&card->ce, &card->fifo, &card->memory, card->ce_range, pixels);
        if (card->ce_ready) {
            card->fill_ready = verifyGm206CeFill(&card->ce);
            if (!card->fill_ready && card->ce.queue.pending) {
                card->ce_ready = FALSE;
                closeGm206Ce(&card->ce);
            }
        }
    }
    struct Gm206VramRange pixels = {card->channel.pixels, card->channel.pixel_bytes};
    if (card->gr_range.size && card->fifo.owned &&
        buildGm206GrContext(&card->gr_context, &card->gr, io, &card->memory, card->gr_range, pixels, card->gr_files) &&
        uploadGm206ClipPrograms(&card->memory, card->gr_context.scratch + CLIP_PROGRAM) &&
        uploadGm206TexturePrograms(&card->memory, card->gr_context.scratch + TEXTURE_PROGRAM) &&
        prepareVertexStream(card)) {
        card->gr_ready = openGm206GrQueue(&card->gr_queue, &card->fifo, &card->gr_context) && verifyGraphics(card);
        card->overlap_ready = card->gr_ready && verifyOverlap(card);
        card->mono_ready = card->overlap_ready && verifyMonoTemplate(card);
        card->invert_ready = card->overlap_ready && verifyInvert(card);
        if (!card->gr_ready && card->gr_queue.fifo && !closeGm206Queue(&card->gr_queue)) {
            abortGm206GrQueue(&card->gr_queue);
        }
    }
}

static void prepareGraphics(struct Gm206Card* card, struct Gm206VramRange* display)
{
    if (!card->acr_range.size) {
        return;
    }
    struct ExecBase* SysBase = card->exec;
    struct Gm206HdmiIo* io = &card->output.display;
    uint8_t* staging = AllocVec(card->acr_size.staging, MEMF_PUBLIC);
    if (!staging) {
        return;
    }
    bool ready = prepareGm206Gr(&card->gr, io, &card->gr_files[GM206_GR_NONCTX], &card->gr_config, card->bios) &&
        openGm206Acr(&card->acr, io, &card->memory, card->acr_range, card->gr_files, staging, card->acr_size.staging) &&
        startGm206GrContextControl(&card->gr, io);
    FreeVec(staging);

    if (ready) {
        uint32_t size = sizeGm206GrContext(&card->gr, gm206VmBigPageShift(&io->registers), *display);
        if (size && display->size > (uint64_t)size + 2 * 65536 + 2 * 4096) {
            // Reserve FECS's requested image and the associated buffers
            // before the display DMA object or P96 can expose any of them.
            uint64_t start = (display->start + display->size - size) & ~UINT64_C(4095);
            card->gr_range = (struct Gm206VramRange){start, size};
            display->size = start - display->start;
            return;
        }
    }
    if (card->gr.powered && (!card->acr.owned || closeGm206Acr(&card->acr, io))) {
        powerDownGm206Gr(&card->gr, io);
    }
}

static BOOL readFirmware(struct Gm206Card* card)
{
    struct ExecBase* SysBase = card->exec;
    struct Library* PCIEBase = card->pci.library;
    struct Gm206HdmiIo* io = &card->output.display;
    UBYTE* image = AllocVec(GM206_PROM_SIZE, MEMF_PUBLIC);
    if (!image) {
        return FALSE;
    }

    unsigned size = copyGm206FirmwareRom(io, image, GM206_PROM_SIZE);
    BOOL ready = FALSE;
    if (size && readGm206DisplayDirectory(image, size, &card->directory)) {
        unsigned pcir = image[0x18] | (unsigned)image[0x19] << 8;
        if (pcir <= size && size - pcir >= 8 &&
            pci_read_config_word(2, card->pci.board) == (image[pcir + 6] | (ULONG)image[pcir + 7] << 8)) {
            enum Gm206ColdResult post = postGm206(io, readNvidiaByte, writeNvidiaByte, image, size);
            if (post == GM206_COLD_READY || post == GM206_COLD_ALREADY) {
                unsigned legacy = card->directory.legacy_size;
                struct Gm206Firmware fw;
                BOOL own_preos = post == GM206_COLD_READY && readGm206Firmware(image, size, &fw) && fw.has_preos;
                unsigned keep = own_preos ? size : legacy;
                card->gr_config_valid = readGm206GrConfig(image, size, &card->gr_config);
                if (card->gr_config_valid && card->gr_config.controls) {
                    unsigned end = card->gr_config.offset + 4u * (card->gr_config.controls + card->gr_config.values);
                    if (keep < end) {
                        keep = end;
                    }
                }
                card->bios = AllocVec(keep, MEMF_PUBLIC);
                if (card->bios) {
                    CopyMem(image, card->bios, keep);
                    if (own_preos) {
                        card->preos = (struct Gm206Preos){card->bios, fw.preos};
                        card->acr.preos = &card->preos;
                    }
                    card->output.rom = card->bios;
                    card->output.rom_size = legacy;
                    card->output.cold_init = post == GM206_COLD_READY;
                    ready = TRUE;
                }
            }
        }
    }

    FreeVec(image);
    return ready;
}

static BOOL findMonitor(struct Gm206Card* card, unsigned available_heads)
{
    struct ExecBase* SysBase = card->exec;
    struct Gm206Output* out = &card->output;
    UBYTE base[128];
    for (unsigned i = 0; findGm206Hdmi(out->rom, out->rom_size, i, &out->port); ++i) {
        unsigned heads = out->port.heads & available_heads;
        if (!heads || !readGm206HdmiEdid(&out->display, &out->port, 0, base)) {
            continue;
        }
        unsigned blocks = 1u + base[126];
        card->edid = AllocVec(128 * blocks, MEMF_PUBLIC);
        if (!card->edid) {
            return FALSE;
        }
        CopyMem(base, card->edid, 128);
        card->edid_size = 128;
        for (unsigned block = 1; block < blocks; ++block) {
            if (!readGm206HdmiEdid(&out->display, &out->port, block, card->edid + block * 128)) {
                break;
            }
            card->edid_size += 128;
        }
        out->head = __builtin_ctz(heads);
        return TRUE;
    }
    return FALSE;
}

static void addClock(struct Gm206Card* card, ULONG hz)
{
    struct Gm206PixelClock clock;
    if (!calculateGm206PixelClock(card->bios, card->directory.legacy_size, card->directory.pll_table,
            card->output.head, hz, &clock)) {
        return;
    }
    unsigned at = card->clock_count;
    while (at && card->clocks[at - 1].hz > clock.hz) {
        --at;
    }
    if (at && card->clocks[at - 1].hz == clock.hz) {
        return;
    }
    for (unsigned j = card->clock_count; j > at; --j) {
        card->clocks[j] = card->clocks[j - 1];
    }
    card->clocks[at] = clock;
    ++card->clock_count;
}

static BOOL buildClockTable(struct Gm206Card* card)
{
    struct ExecBase* SysBase = card->exec;
    // P96 enumerates an indexed list. Include the quarter-MHz mode-editor
    // steps, the two legacy VGA clocks, and the monitor's exact detailed clocks.
    unsigned blocks = card->edid_size / 128;
    unsigned capacity = (340 - 25) * 4 + 1 + 2 + 6 * blocks;
    card->clocks = AllocVec(capacity * sizeof(*card->clocks), MEMF_PUBLIC);
    if (!card->clocks) {
        return FALSE;
    }
    for (ULONG hz = 25000000; hz <= 340000000; hz += 250000) {
        addClock(card, hz);
    }
    addClock(card, 25175000);
    addClock(card, 28322000);
    for (unsigned i = 0; i < blocks; ++i) {
        const UBYTE* edid = card->edid + 128 * i;
        unsigned start = i ? edid[2] : 54;
        if (i && (edid[0] != 2 || start < 4)) {
            continue;
        }
        for (unsigned j = start; j + 18 <= 127; j += 18) {
            ULONG hz = (edid[j] | (ULONG)edid[j + 1] << 8) * 10000;
            if (hz && hz <= 340000000) {
                addClock(card, hz);
            }
        }
    }
    return card->clock_count != 0;
}

static BOOL acquireCard(struct Gm206Card* card)
{
    struct ExecBase* SysBase = card->exec;
    struct Gm206Output* out = &card->output;
    out->display = (struct Gm206HdmiIo){nvidiaRegisterAccess(&card->pci), writeNvidiaRegister, &card->timer, delayNvidiaUs};
    out->firmware_io = (struct NvidiaPostIo){&card->pci, out->display.registers.read32, writeNvidiaRegister,
        readNvidiaByte, writeNvidiaByte, delayNvidiaUs, &card->timer};
    card->timer.request.tr_node.io_Message.mn_Length = sizeof(card->timer.request);
    if (OpenDevice(TIMERNAME, UNIT_MICROHZ, &card->timer.request.tr_node, 0)) {
        card->timer.request.tr_node.io_Device = NULL;
        return FALSE;
    }

    struct Device* TimerBase = card->timer.request.tr_node.io_Device;
    struct EClockVal now;
    card->timer.frequency = ReadEClock(&now);
    struct NvidiaDisplay display;
    if (!card->timer.frequency || !readFirmware(card) || readGm206Display(&out->display.registers, &display) != NVIDIA_DISPLAY_OK) {
        return FALSE;
    }
    for (unsigned i = 0; i < display.head_count; ++i) {
        if (display.heads[i].pixel_clock_hz) {
            return FALSE;
        }
    }
    for (unsigned i = 0; i < GM206_MAX_SORS; ++i) {
        if (display.sors[i].heads) {
            return FALSE;
        }
    }
    struct Gm206Vram vram;
    if (!findMonitor(card, display.head_mask) || !buildClockTable(card) ||
        !mapAperture(card) || !readGm206Vram(&out->display.registers, &vram) ||
        !bindGm206Hdmi(&out->display, &out->port, &out->binding) ||
        !initGm206OutputCaps(&out->display, out->head, out->binding.sor)) {
        return FALSE;
    }

    struct NvidiaRegisters aperture = {card, card->bar1_size, readVram};
    card->memory = (struct Gm206Memory){aperture, writeVram};
    struct Gm206VramRange display_range;
    if (!findGm206VramRange(&out->display, vram.normal, aperture.size, &display_range)) {
        return FALSE;
    }
    InitSemaphore(&card->engine_lock);
    if (card->gr_config_valid) {
        readGrFiles(card);
    }
    reserveEngines(card, &display_range);
    prepareGraphics(card, &display_range);
    UBYTE* instance = AllocVec(GM206_DISPLAY_INSTANCE_BYTES, MEMF_PUBLIC);
    if (!instance) {
        return FALSE;
    }
    BOOL ok = openGm206Channel(&card->channel, &out->display, &aperture, writeVram, display_range,
        instance, GM206_DISPLAY_INSTANCE_BYTES);
    FreeVec(instance);
    if (!ok) {
        return FALSE;
    }
    out->ch = &card->channel;
    out->lut_offset = 512;
    return writeGm206LinearLut(card->bar1 + card->channel.dma_base + out->lut_offset, GM206_LINEAR_LUT_BYTES);
}

static BOOL releaseCard(struct Gm206Card* card)
{
    struct Library* PCIEBase = card->pci.library;
    struct ExecBase* SysBase = card->exec;
    if (card->async.count) {
        waitAsync(card, card->async.issued);
    }
    if (card->gr_context.bound || !closeGm206Queue(&card->gr_queue)) {
        return FALSE;
    }
    if (card->ce.queue.fifo && !closeGm206Ce(&card->ce)) {
        return FALSE;
    }
    if (card->acr.owned && !closeGm206Acr(&card->acr, &card->output.display)) {
        return FALSE;
    }
    if (card->gr.powered && !powerDownGm206Gr(&card->gr, &card->output.display)) {
        return FALSE;
    }
    if (card->fifo.owned && !closeGm206Fifo(&card->fifo)) {
        return FALSE;
    }
    if (card->channel.owned && !closeGm206Channel(&card->channel)) {
        return FALSE;
    }
    if (card->vertex_allocation) {
        if (card->enabled_master) {
            UWORD command = pci_read_config_word(4, card->pci.board);
            if (command == 0xffff) {
                return FALSE;
            }
            pci_write_config_word(4, command & ~4u, card->pci.board);
            if (pci_read_config_word(4, card->pci.board) & 4) {
                return FALSE;
            }
            card->enabled_master = FALSE;
        }
        ReleaseDMAMemoryForBoard(card->pci.board, card->vertex_allocation, card->vertex_bytes + 4095);
        card->vertex_allocation = NULL;
        card->vertex_data = NULL;
        card->vertex_bytes = 0;
    }
    if (card->async.allocation) {
        ReleaseDMAMemoryForBoard(card->pci.board, card->async.allocation, ASYNC_SLOTS * VERTEX_BYTES + 4095);
        card->async.allocation = NULL;
        card->async.data = NULL;
    }
    if (card->output.binding.links && !unbindGm206Hdmi(&card->output.display, &card->output.binding)) {
        return FALSE;
    }
    if (card->bar1) {
        ReleasePCIRegion(card->pci.board, card->bar1);
        card->bar1 = NULL;
    }
    if (card->timer.request.tr_node.io_Device) {
        CloseDevice(&card->timer.request.tr_node);
        card->timer.request.tr_node.io_Device = NULL;
    }
    FreeVec(card->clocks);
    FreeVec(card->edid);
    FreeVec(card->bios);
    freeGrFiles(card);
    card->clocks = NULL;
    card->edid = NULL;
    card->bios = NULL;
    card->acr.preos = NULL;
    return !card->pci.board || releaseNvidiaRegisters(&card->pci);
}

struct Gm206Card* findGm206Board(struct List* boards, struct BoardInfo* board)
{
    for (struct Node* node = boards->lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct Gm206Card* card = (APTR)node;
        if (card->board == board) {
            return card;
        }
    }
    return NULL;
}

BOOL findGm206Card(struct List* boards, struct BoardInfo* board, struct ExecBase* SysBase)
{
    struct Library* PCIEBase = OpenLibrary("pcie.library", 2);
    if (!PCIEBase) {
        return FALSE;
    }
    struct pci_dev* device = NULL;
    while ((device = pci_find_device(0x10de, 0x1401, device))) {
        struct Gm206Card* card = AllocVec(sizeof(*card), MEMF_PUBLIC | MEMF_CLEAR);
        if (!card) {
            break;
        }
        card->exec = SysBase;
        if (claimNvidiaRegisters(PCIEBase, device, &card->pci, TRUE) == NVIDIA_PCI_OK && acquireCard(card)) {
            card->board = board;
            board->MemoryBase = card->bar1 + card->channel.pixels;
            board->MemorySize = card->channel.pixel_bytes;
            board->RegisterBase = card->pci.registers;
            board->MemoryIOBase = card->pci.registers;
            board->MemorySpaceBase = board->MemoryBase;
            board->MemorySpaceSize = board->MemorySize;
            AddTail(boards, &card->node);
            return TRUE;
        }
        if (!releaseCard(card)) {
            AddTail(boards, &card->node);
            return FALSE;
        }
        FreeVec(card);
    }
    CloseLibrary(PCIEBase);
    return FALSE;
}

BOOL releaseGm206Cards(struct List* boards, struct ExecBase* SysBase)
{
    while (boards->lh_Head->ln_Succ) {
        struct Gm206Card* card = (APTR)boards->lh_Head;
        struct Library* pci = card->pci.library;
        if (card->initialized || !releaseCard(card)) {
            return FALSE;
        }
        CloseLibrary(pci);
        Remove(&card->node);
        FreeVec(card);
    }
    return TRUE;
}

unsigned gm206ClockCount(const struct Gm206Card* card)
{
    return card->clock_count;
}

static LONG resolveClock(struct BoardInfo* board asm("a0"), struct ModeInfo* mode asm("a1"), ULONG hz asm("d0"),
    RGBFTYPE format asm("d7"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    if (!mode || !hz || (format != RGBFB_R5G6B5PC && format != RGBFB_B8G8R8A8)) {
        return -1;
    }
    unsigned low = 0, high = card->clock_count - 1;
    while (low < high) {
        unsigned mid = low + (high - low) / 2;
        if (card->clocks[mid].hz < hz) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    if (low && card->clocks[low].hz > hz && hz - card->clocks[low - 1].hz <= card->clocks[low].hz - hz) {
        --low;
    }
    const struct Gm206PixelClock* clock = &card->clocks[low];
    ULONG error = clock->hz > hz ? clock->hz - hz : hz - clock->hz;
    if (error > hz / 200) {
        return -1;
    }
    mode->PixelClock = clock->hz;
    mode->pll1.Numerator = clock->n;
    mode->pll2.Denominator = clock->m;
    return low;
}

static ULONG getClock(struct BoardInfo* board asm("a0"), struct ModeInfo* mode asm("a1"), ULONG index asm("d0"),
    RGBFTYPE format asm("d7"))
{
    (void)mode;
    struct Gm206Card* card = (APTR)board->CardData[0];
    return index < card->clock_count && (format == RGBFB_R5G6B5PC || format == RGBFB_B8G8R8A8)
        ? card->clocks[index].hz : 0;
}

static BOOL updateDisplay(struct Gm206Card* card)
{
    if (!card->selected || !card->mode.width || !card->surface.width) {
        return TRUE;
    }
    return setGm206Output(&card->output, &card->mode, &card->surface, card->viewport, card->visible);
}

static void setGeometry(struct BoardInfo* board asm("a0"), struct ModeInfo* mode asm("a1"), BOOL border asm("d0"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    if (!mode || !mode->Width || !mode->Height || !mode->PixelClock ||
        (mode->Depth != 16 && mode->Depth != 32) ||
        (mode->Flags & ~(GMF_HPOLARITY | GMF_VPOLARITY | GMF_ALWAYSBORDER))) {
        return;
    }
    struct NvidiaMode timing = {.width = mode->Width, .height = mode->Height, .htotal = mode->HorTotal,
        .vtotal = mode->VerTotal, .hsync_start = mode->Width + mode->HorSyncStart,
        .hsync_end = mode->Width + mode->HorSyncStart + mode->HorSyncSize,
        .vsync_start = mode->Height + mode->VerSyncStart, .vsync_end = mode->Height + mode->VerSyncStart + mode->VerSyncSize,
        .pixel_clock_hz = mode->PixelClock, .output_depth = 24,
        .negative_hsync = !!(mode->Flags & GMF_HPOLARITY), .negative_vsync = !!(mode->Flags & GMF_VPOLARITY)};
    if (!mode->HorSyncSize || !mode->VerSyncSize || timing.hsync_end > timing.htotal || timing.vsync_end > timing.vtotal) {
        return;
    }
    if (card->viewport.width != mode->Width || card->viewport.height != mode->Height || board->Depth != mode->Depth) {
        card->surface.width = 0;
    }
    card->mode = timing;
    board->ModeInfo = mode;
    board->Depth = mode->Depth;
    board->Border = border;
    updateDisplay(card);
}

static void setPanning(struct BoardInfo* board asm("a0"), UBYTE* memory asm("a1"), UWORD width asm("d0"),
    UWORD height asm("d3"), WORD x asm("d1"), WORD y asm("d2"), RGBFTYPE format asm("d7"))
{
    (void)height; // Not supplied by older rtg.library versions.
    waitBlitter(board);
    struct Gm206Card* card = (APTR)board->CardData[0];
    struct ModeInfo* mode = board->ModeInfo;
    unsigned bytes = format == RGBFB_R5G6B5PC ? 2 : format == RGBFB_B8G8R8A8 ? 4 : 0;
    ULONG offset = (ULONG)memory - (ULONG)board->MemoryBase;
    if (!mode || !bytes || x < 0 || y < 0 || mode->Depth != 8 * bytes ||
        (unsigned)x + mode->Width > width || offset >= board->MemorySize || (offset & 511)) {
        return;
    }
    ULONG pitch = board->CalculateBytesPerRow(board, width, 0, NULL, format);
    ULONG rows = (ULONG)y + mode->Height;
    if (!pitch || rows > 65535 || (uint64_t)(rows - 1) * pitch + (ULONG)width * bytes > board->MemorySize - offset) {
        return;
    }

    card->surface = (struct Gm206Surface){.address = card->channel.pixels - card->channel.dma_base + offset,
        .bytes = board->MemorySize - offset, .width = width, .height = rows, .pitch = pitch,
        .format = bytes == 2 ? GM206_R5G6B5 : GM206_A8R8G8B8};
    card->viewport = (struct Gm206Rect){.x = x, .y = y, .width = mode->Width, .height = mode->Height};
    if (updateDisplay(card)) {
        board->XOffset = x;
        board->YOffset = y;
    }
}

static BOOL setDisplay(struct BoardInfo* board asm("a0"), BOOL enabled asm("d0"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    if (card->selected && card->mode.width && card->surface.width && !displayGm206Output(&card->output, !!enabled)) {
        return FALSE;
    }
    card->visible = !!enabled;
    return TRUE;
}

static BOOL setSwitch(struct BoardInfo* board asm("a0"), BOOL enabled asm("d0"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    BOOL previous = board->MoniSwitch;
    if (card->selected != !!enabled) {
        card->selected = !!enabled;
        if (!(enabled ? updateDisplay(card) : blankGm206Output(&card->output))) {
            card->selected = !enabled;
            return previous;
        }
    }
    board->MoniSwitch = !!enabled;
    return previous;
}

static BOOL syncState(struct BoardInfo* board asm("a0"), BOOL expected asm("d0"))
{
    (void)expected;
    struct Gm206Card* card = (APTR)board->CardData[0];
    const struct NvidiaRegisters* io = &card->output.display.registers;
    unsigned h = card->output.head;
    if (!card->selected || !card->mode.height) {
        return FALSE;
    }
    uint32_t line = io->read32(io->context, 0x616340 + h * 0x800) & 0xffff;
    uint32_t end = io->read32(io->context, 0x64041c + h * 0x300) >> 16;
    uint32_t start = io->read32(io->context, 0x640420 + h * 0x300) >> 16;
    return line <= end || line > start;
}

static void waitSync(struct BoardInfo* board asm("a0"), BOOL end asm("d0"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    if (!card->selected || !card->mode.height) {
        return;
    }
    struct Device* TimerBase = card->timer.request.tr_node.io_Device;
    struct EClockVal start, now;
    ReadEClock(&start);
    while (syncState(board, end) == !!end) {
        ReadEClock(&now);
        if (now.ev_lo - start.ev_lo >= card->timer.frequency / 10) {
            break;
        }
    }
}

static void publishEdid(struct Gm206Card* card)
{
    struct ExecBase* SysBase = card->exec;
    struct DosLibrary* DOSBase = (APTR)OpenLibrary("dos.library", 37);
    if (!DOSBase) {
        return;
    }
    char name[] = "P96-" GM206_BOARD_NAME "-0000.edid";
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < 4; ++i) {
        name[sizeof(name) - 7 - i] = digits[(card->board->BoardNum >> (4 * i)) & 15];
    }
    if (!card->edid || card->edid_size != 128 * (1u + card->edid[126]) ||
        !SetVar(name, (CONST_STRPTR)card->edid, card->edid_size, GVF_GLOBAL_ONLY | GVF_BINARY_VAR)) {
        DeleteVar(name, GVF_GLOBAL_ONLY);
    }
    CloseLibrary((APTR)DOSBase);
}

// Delegate allocation and migration to P96. Rounding every chunk keeps
// displayable bitmaps on the GM206 scanout engine's 512-byte boundary.
static APTR allocate(struct BoardInfo* board asm("a0"), ULONG size asm("d0"), BOOL force asm("d1"), BOOL system asm("d2"),
    ULONG pitch asm("d3"), struct ModeInfo* mode asm("a1"), RGBFTYPE format asm("d7"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    if (!size || size > ~511UL) {
        return NULL;
    }
    return card->allocate(board, (size + 511) & ~511UL, force, system, pitch, mode, format);
}

static APTR allocateAbsolute(struct BoardInfo* board asm("a0"), ULONG size asm("d0"), char* target asm("a1"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    if (!size || size > ~511UL || ((ULONG)target & 511)) {
        return NULL;
    }
    return card->allocate_abs(board, (size + 511) & ~511UL, target);
}

static BOOL drawingSurface(struct Gm206Card* card, const struct RenderInfo* ri, RGBFTYPE format,
    WORD y, WORD height, struct Gm206Surface* surface)
{
    unsigned cpp = format == RGBFB_R5G6B5PC ? 2 : format == RGBFB_B8G8R8A8 ? 4 : 0;
    if (!ri || !ri->Memory || !cpp || ri->BytesPerRow <= 0 || y < 0 || height <= 0) {
        return FALSE;
    }
    ULONG offset = (ULONG)ri->Memory - (ULONG)card->board->MemoryBase;
    if (offset >= card->board->MemorySize) {
        return FALSE;
    }
    *surface = (struct Gm206Surface){
        .address = card->channel.pixels + offset, .bytes = card->board->MemorySize - offset,
        .pitch = ri->BytesPerRow, .width = ri->BytesPerRow / cpp, .height = (unsigned)y + height,
        .format = cpp == 2 ? GM206_R5G6B5 : GM206_A8R8G8B8,
    };
    return TRUE;
}

static BOOL finishDrawing(struct Gm206Card* card, enum Gm206Submit result)
{
    if (result == GM206_IN_FLIGHT) {
        // Retire the copy before the CPU or graphics engine uses its bitmap.
        while (!drainGm206Ce(&card->ce)) {
            if (closeGm206Ce(&card->ce)) {
                card->ce_ready = FALSE;
                card->fill_ready = FALSE;
                return FALSE;
            }
        }
    }
    return result != GM206_NOT_SUBMITTED;
}

static struct Gm206Card* renderingCard(struct List* boards, const struct RenderInfo* surface)
{
    if (!surface || !surface->Memory) {
        return NULL;
    }

    for (struct Node* node = boards->lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct Gm206Card* card = (APTR)node;
        if (card->initialized && card->ce_ready && card->gr_ready &&
            (ULONG)surface->Memory - (ULONG)card->board->MemoryBase < card->board->MemorySize) {
            return card;
        }
    }
    return NULL;
}

struct BoardInfo* gm206DrawingBoard(struct List* boards, const struct RenderInfo* surface)
{
    struct Gm206Card* card = renderingCard(boards, surface);
    return card ? card->board : NULL;
}

static uint32_t floatBits(FLOAT f)
{
    union { FLOAT f; uint32_t u; } bits = {.f = f};
    return bits.u;
}

static BOOL renderSurface(struct Gm206Card* card, const struct G84DrawTarget* target,
    struct Gm206Surface* surface, struct Gm206Rect* rect)
{
    const struct RenderInfo* ri = target->surface;
    if (!target->width || !target->height || !drawingSurface(card, ri, ri->RGBFormat, 0, target->height, surface) ||
        target->width > surface->width || (uint64_t)surface->pitch * target->height > surface->bytes ||
        target->scissor_x > target->width || target->scissor_width > target->width - target->scissor_x ||
        target->scissor_y > target->height || target->scissor_height > target->height - target->scissor_y) {
        return FALSE;
    }

    surface->width = target->width;
    surface->bytes = surface->pitch * target->height;
    *rect = (struct Gm206Rect){target->scissor_x, target->scissor_y, target->scissor_width, target->scissor_height};
    return TRUE;
}

static BOOL renderPlane(const struct Gm206Card* card, APTR plane, unsigned width, unsigned height, unsigned cpp,
    uint32_t* pitch, uint64_t* address, uint64_t* bytes)
{
    uint32_t offset = (ULONG)plane - (ULONG)card->board->MemoryBase;
    uint32_t rows = (height + 7u) & ~7u;
    *pitch = (width * cpp + 63u) & ~63u;
    *bytes = (uint64_t)*pitch * rows;
    if (!plane || offset >= card->board->MemorySize || *bytes > card->board->MemorySize - offset) {
        return FALSE;
    }
    *address = card->channel.pixels + offset;
    return !(*address & 4095);
}

static BOOL completeGraphics(struct Gm206Card* card, enum Gm206Submit status)
{
    if (status == GM206_IN_FLIGHT) {
        while (!drainGm206Queue(&card->gr_queue)) {
            if (abortGm206GrQueue(&card->gr_queue)) {
                card->gr_ready = FALSE;
                return FALSE;
            }
        }
        return TRUE;
    }
    return status == GM206_COMPLETED;
}

static BOOL submitTriangles(struct Gm206Card* card, const struct G84DrawTarget* target, const struct Gm206Surface* surface,
    struct Gm206Rect rect, const struct Gm206GrState* state, const struct G84ClipVertex* vertices,
    const struct G84TextureCoordinates* uv, unsigned count)
{
    if (!vertices || !count || count > NVIDIA_TRIANGLE_BATCH_MAX || count % 3) {
        return FALSE;
    }

    bool textured = state && state->textures;
    if (textured && !uv) {
        return FALSE;
    }
    uint32_t viewport[6];
    for (unsigned i = 0; i < 3; ++i) {
        viewport[i] = floatBits(target->scale[i]);
        viewport[i + 3] = floatBits(target->translate[i]);
    }
    uint32_t packet[256];
    uint32_t seq = nextGm206Sequence(&card->gr_queue);
    struct Gm206GrContext* ctx = &card->gr_context;
    uint64_t program = ctx->scratch_va + (textured ? TEXTURE_PROGRAM : CLIP_PROGRAM);
    size_t words = encodeGm206TiledTriangles(surface, rect, state, viewport, program,
        ctx->scratch_va + VERTEX_DATA, count, card->gr_queue.fence_va, seq, packet, 256);
    if (!words) {
        return FALSE;
    }

    if (card->vertex_data) {
        ULONG* output = card->vertex_data;
        for (unsigned i = 0; i < count; ++i) {
            *output++ = __builtin_bswap32(floatBits(vertices[i].x));
            *output++ = __builtin_bswap32(floatBits(vertices[i].y));
            *output++ = __builtin_bswap32(floatBits(vertices[i].z));
            *output++ = __builtin_bswap32(floatBits(vertices[i].w));
            *output++ = __builtin_bswap32(vertices[i].rgba);
            if (textured) {
                *output++ = __builtin_bswap32(floatBits(uv[i].s0));
                *output++ = __builtin_bswap32(floatBits(uv[i].t0));
                *output++ = __builtin_bswap32(floatBits(uv[i].s1));
                *output++ = __builtin_bswap32(floatBits(uv[i].t1));
            }
        }

        struct ExecBase* SysBase = card->exec;
        ULONG bytes = count * (textured ? 36 : 20);
        ULONG prepared = bytes;
        CachePreDMA(card->vertex_data, &prepared, DMA_ReadFromRAM);
        if (prepared != bytes) {
            CachePostDMA(card->vertex_data, &prepared, DMA_ReadFromRAM);
            return FALSE;
        }
        BOOL completed = completeGraphics(card, submitGm206Queue(&card->gr_queue, packet, words, seq));
        // completeGraphics returns only after the fence or a quiescing abort.
        // The serialized caller may reuse this stream only after that point.
        CachePostDMA(card->vertex_data, &prepared, DMA_ReadFromRAM);
        return completed;
    }

    for (unsigned i = 0; i < count; ++i) {
        uint32_t off = ctx->scratch + VERTEX_DATA + i * (textured ? 36 : 20);
        writeVram(card, off, floatBits(vertices[i].x));
        writeVram(card, off + 4, floatBits(vertices[i].y));
        writeVram(card, off + 8, floatBits(vertices[i].z));
        writeVram(card, off + 12, floatBits(vertices[i].w));
        writeVram(card, off + 16, vertices[i].rgba);
        if (textured) {
            writeVram(card, off + 20, floatBits(uv[i].s0));
            writeVram(card, off + 24, floatBits(uv[i].t0));
            writeVram(card, off + 28, floatBits(uv[i].s1));
            writeVram(card, off + 32, floatBits(uv[i].t1));
        }
    }
    return completeGraphics(card, submitGm206Queue(&card->gr_queue, packet, words, seq));
}

// A P96 bitmap can have a smaller alignment than a pitch-linear B197 target.
// Copy only the scissor rectangle to and from an aligned GPU surface.
static BOOL drawLinear(struct Gm206Card* card, const struct G84DrawTarget* target,
    const struct Gm206Surface* surface, struct Gm206Rect rect, const struct G84ClipVertex* vertices, UWORD count)
{
    if (!((surface->address | surface->pitch) & 127)) {
        return submitTriangles(card, target, surface, rect, NULL, vertices, NULL, count);
    }

    struct BoardInfo* board = card->board;
    struct Gm206Surface aligned = *surface;
    unsigned cpp = surface->format == GM206_R5G6B5 ? 2 : 4;
    aligned.pitch = (surface->width * cpp + 127) & ~127u;
    aligned.bytes = (uint64_t)aligned.pitch * surface->height;
    if (aligned.bytes + 127 > board->MemorySize || !board->AllocCardMem || !board->FreeCardMem) {
        return FALSE;
    }

    APTR storage = board->AllocCardMem(board, (ULONG)aligned.bytes + 127, FALSE, FALSE, 0, NULL, RGBFB_NONE);
    if (!storage) {
        return FALSE;
    }
    ULONG offset = (ULONG)storage - (ULONG)board->MemoryBase;
    BOOL ok = FALSE;
    if (offset <= board->MemorySize - (ULONG)aligned.bytes - 127) {
        aligned.address = (card->channel.pixels + offset + 127) & ~UINT64_C(127);
        ok = finishDrawing(card, copyGm206Ce(&card->ce, surface, &aligned, rect, rect.x, rect.y)) &&
            submitTriangles(card, target, &aligned, rect, NULL, vertices, NULL, count) &&
            finishDrawing(card, copyGm206Ce(&card->ce, &aligned, surface, rect, rect.x, rect.y));
    }
    board->FreeCardMem(board, storage);
    return ok;
}

BOOL drawGm206Triangles(struct List* boards, const struct G84DrawTarget* target,
    const struct G84ClipVertex* vertices, UWORD count)
{
    struct Gm206Card* card = target ? renderingCard(boards, target->surface) : NULL;
    struct Gm206Surface surface;
    struct Gm206Rect rect;
    if (!card || !renderSurface(card, target, &surface, &rect)) {
        return FALSE;
    }

    struct ExecBase* SysBase = card->exec;
    lockSynchronous(card);
    BOOL ok = card->gr_ready && (!rect.width || !rect.height ||
        drawLinear(card, target, &surface, rect, vertices, count));
    ReleaseSemaphore(&card->engine_lock);
    return ok;
}

static BOOL submitProgram(struct Gm206Card* card, const struct NvidiaProgramDraw* draw,
    const struct Gm206Surface* tiled, struct Gm206Rect rect, struct Gm206GrState* gr,
    const struct NvidiaProgramSamplers* samplers);

static BOOL appendProgram(struct Gm206Card* card, struct ProgramBatch* batch,
    const struct Gm206Surface* tiled, struct Gm206Rect rect, struct Gm206GrState* gr);

static BOOL renderCommand(struct Gm206Card* card, const struct G84RenderCommand* command,
    const struct NvidiaProgramDraw* programmable, const struct NvidiaProgramSamplers* samplers,
    const struct NvidiaStencilState* stencil, struct ProgramBatch* batch)
{
    const struct G84RenderState* state = command->state;
    const struct G84DrawTarget* target = &state->target;
    struct Gm206Surface linear;
    struct Gm206Rect rect;
    if (!renderSurface(card, target, &linear, &rect) || command->operation > NVIDIA_RENDER_STORE) {
        return FALSE;
    }
    struct Gm206Surface tiled = linear;
    if (!renderPlane(card, state->color, tiled.width, tiled.height, tiled.format == GM206_R5G6B5 ? 2 : 4,
        &tiled.pitch, &tiled.address, &tiled.bytes)) {
        return FALSE;
    }

    if (tiled.address < linear.address + linear.bytes && linear.address < tiled.address + tiled.bytes) {
        return FALSE;
    }
    uint64_t color_offset = tiled.address;
    tiled.address += GM206_COLOR_VA;

    uint32_t packet[128];
    struct Gm206Queue* queue = &card->ce.queue;
    if (command->operation == NVIDIA_RENDER_LOAD || command->operation == NVIDIA_RENDER_STORE) {
        uint32_t seq = nextGm206Sequence(queue);
        size_t n = encodeGm206ColorTransfer(&linear, &tiled, command->operation == NVIDIA_RENDER_STORE,
            queue->fence_va, seq, packet, 128);
        return n && finishDrawing(card, submitGm206Queue(queue, packet, n, seq));
    }
    if (!rect.width || !rect.height) {
        return TRUE;
    }

    struct Gm206GrState gr = {
        .depth_func = state->depth_func, .depth_write = state->depth_write,
        .depth_value = floatBits(command->depth_value), .alpha_ref = floatBits(state->alpha_ref),
        .alpha_func = state->alpha_func, .blend = state->blend,
        .src_rgb = state->src_rgb, .dst_rgb = state->dst_rgb, .src_alpha = state->src_alpha, .dst_alpha = state->dst_alpha,
        .equation_rgb = state->equation_rgb, .equation_alpha = state->equation_alpha,
        .polygon_offset = state->polygon_offset, .offset_factor = floatBits(state->offset_factor),
        .offset_units = floatBits(state->offset_units), .channels = state->color_mask
    };

    if (stencil) {
        gr.stencil_test = stencil->enabled;
        gr.clear_stencil = stencil->clear;
        gr.stencil_value = stencil->clear_value;
        gr.front_face = stencil->front_face;
        const struct NvidiaStencilFace* faces[] = {&stencil->front, &stencil->back};
        for (unsigned i = 0; i < 2; ++i) {
            const struct NvidiaStencilFace* face = faces[i];
            gr.stencil[i] = (struct Gm206StencilFace){
                .func = face->function, .fail = face->stencil_fail, .zfail = face->depth_fail, .zpass = face->pass,
                .ref = face->reference, .read_mask = face->read_mask, .write_mask = face->write_mask
            };
        }
    }

    if (batch && batch->raster) {
        gr.raster_face = true;
        gr.front_face = batch->raster->front_face;
        gr.cull_face = batch->raster->cull_face;
    }
    if (gr.front_face == 0x900 || gr.front_face == 0x901) {
        // B197 uses an upper-left window origin. Reflect winding for both
        // stencil and polygon facing when the viewport does not already do so.
        if (!((floatBits(target->scale[0]) ^ floatBits(target->scale[1])) >> 31)) {
            gr.front_face ^= 1;
        }
    }

    if (state->depth_bits) {
        uint64_t bytes;
        uint64_t alias;
        switch (state->depth_bits) {
            case 16:
                alias = GM206_Z16_VA;
                break;
            case 24:
                alias = GM206_Z24S8_VA;
                break;
            case 32:
                alias = GM206_ZF32_VA;
                break;
            default:
                return FALSE;
        }
        if (!renderPlane(card, state->depth, tiled.width, tiled.height, state->depth_bits == 16 ? 2 : 4,
                &gr.depth_pitch, &gr.depth, &bytes) ||
            (gr.depth < color_offset + tiled.bytes && color_offset < gr.depth + bytes) ||
            (gr.depth < linear.address + linear.bytes && linear.address < gr.depth + bytes)) {
            return FALSE;
        }
        gr.depth_bits = state->depth_bits;
        gr.depth += alias;
    }
    if (command->operation == NVIDIA_RENDER_CLEAR) {
        gr.clear_depth = state->depth_bits && command->clear_depth;
        gr.channels = command->clear_channels;
        uint32_t color[4];
        for (unsigned i = 0; i < 4; ++i) {
            color[i] = floatBits(command->color_value[i]);
        }
        if (batch) {
            return appendGm206Clear(&batch->push, &tiled, rect, &gr, color);
        }
        queue = &card->gr_queue;
        uint32_t seq = nextGm206Sequence(queue);
        size_t n = encodeGm206TiledClear(&tiled, rect, &gr, color, queue->fence_va, seq, packet, 128);
        return n && completeGraphics(card, submitGm206Queue(queue, packet, n, seq));
    }
    for (unsigned i = 0; i < 4; ++i) {
        gr.blend_color[i] = floatBits(state->blend_color[i]);
    }
    if (batch) {
        return appendProgram(card, batch, &tiled, rect, &gr);
    }
    if (programmable) {
        BOOL ok = submitProgram(card, programmable, &tiled, rect, &gr, samplers);
        if (ok && programmable->vertices && gr.stencil_test) {
            card->gr_context.legacy_front_face = gr.front_face;
        }
        return ok;
    }
    struct Gm206TextureBindings textures;
    if (state->textures[0].rgba) {
        if (!command->coordinates) {
            return FALSE;
        }
        struct Gm206GrContext* ctx = &card->gr_context;
        textures = (struct Gm206TextureBindings){
            .images = ctx->scratch_va + IMAGE_DESCRIPTORS, .samplers = ctx->scratch_va + SAMPLER_DESCRIPTORS,
            .handles = ctx->scratch_va + TEXTURE_HANDLES, .units = state->textures[1].rgba ? 2 : 1
        };
        struct Gm206TextureDescriptor descriptors[2];
        for (unsigned i = 0; i < textures.units; ++i) {
            const struct G84TextureView* view = &state->textures[i];
            uint32_t offset = (ULONG)view->rgba - (ULONG)card->board->MemoryBase;
            if (offset >= card->board->MemorySize) {
                return FALSE;
            }
            struct Gm206Texture texture = {
                card->channel.pixels + offset, card->board->MemorySize - offset,
                view->pitch, view->width, view->height, view->clamp_s, view->clamp_t, view->min_linear, view->mag_linear
            };
            if (!describeGm206Texture(&texture, &descriptors[i])) {
                return FALSE;
            }
        }
        // Fixed-function textures share scratch memory with the shader pools.
        card->valid_samplers = 0;
        for (unsigned i = 0; i < textures.units; ++i) {
            for (unsigned j = 0; j < 8; ++j) {
                writeVram(card, ctx->scratch + IMAGE_DESCRIPTORS + 32 * i + 4 * j, descriptors[i].image[j]);
                writeVram(card, ctx->scratch + SAMPLER_DESCRIPTORS + 32 * i + 4 * j, descriptors[i].sampler[j]);
            }
        }
        gr.textures = &textures;
    } else if (state->textures[1].rgba) {
        return FALSE;
    }
    BOOL ok = submitTriangles(card, target, &tiled, rect, &gr, command->vertices, command->coordinates, command->count);
    if (ok && gr.stencil_test) {
        card->gr_context.legacy_front_face = gr.front_face;
    }
    return ok;
}

BOOL renderGm206(struct List* boards, const struct G84RenderCommand* command, const struct NvidiaStencilState* stencil)
{
    struct Gm206Card* card = renderingCard(boards, command->state->target.surface);
    if (!card) {
        return FALSE;
    }

    struct ExecBase* SysBase = card->exec;
    lockSynchronous(card);
    BOOL ok = card->gr_ready && card->ce_ready && renderCommand(card, command, NULL, NULL, stencil, NULL);
    ReleaseSemaphore(&card->engine_lock);
    return ok;
}

static void fillRect(struct BoardInfo* board asm("a0"), struct RenderInfo* ri asm("a1"), WORD x asm("d0"),
    WORD y asm("d1"), WORD width asm("d2"), WORD height asm("d3"), ULONG pen asm("d4"), UBYTE mask asm("d5"),
    RGBFTYPE format asm("d7"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    struct Gm206Surface dst;
    BOOL filled = FALSE;
    if (mask == 255 && x >= 0 && width > 0 && drawingSurface(card, ri, format, y, height, &dst)) {
        struct ExecBase* SysBase = card->exec;
        const struct Gm206Rect rect = {x, y, width, height};

        ObtainSemaphore(&card->engine_lock);
        // Keep dependent P96 drawing on its existing queue until it drains.
        // An independent fill can still use the copy engine.
        if (card->async.p96_pending && card->gr_ready && card->invert_ready) {
            uint32_t packet[GM206_2D_FILL_WORDS + 7];
            if (encodeGm206Fill(&dst, rect, pen, packet, GM206_2D_FILL_WORDS)) {
                filled = submitP96Graphics(card, packet, GM206_2D_FILL_WORDS, NULL) != GM206_NOT_SUBMITTED;
            }
        }
        if (!filled) {
            if (card->async.count) {
                waitAsync(card, card->async.issued);
            }
            if (card->fill_ready) {
                filled = deferGm206CeFill(&card->ce, &dst, rect, pen) != GM206_NOT_SUBMITTED;
            }
        }
        ReleaseSemaphore(&card->engine_lock);
    }
    if (!filled) {
        waitBlitter(board);
        board->FillRectDefault(board, ri, x, y, width, height, pen, mask, format);
    }
}

static void invertRect(struct BoardInfo* board asm("a0"), struct RenderInfo* ri asm("a1"), WORD x asm("d0"),
    WORD y asm("d1"), WORD width asm("d2"), WORD height asm("d3"), UBYTE mask asm("d4"), RGBFTYPE format asm("d7"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    const unsigned min_pixels = 640;
    struct Gm206Surface dst;
    enum Gm206Submit result = GM206_NOT_SUBMITTED;

    if (mask == 255 && x >= 0 && width > 0 && height > 0 && (unsigned)width * height >= min_pixels &&
        drawingSurface(card, ri, format, y, height, &dst)) {
        uint32_t packet[GM206_2D_INVERT_WORDS + 7];
        const struct Gm206Rect rect = {x, y, width, height};
        if (encodeGm206Invert(&dst, rect, packet, GM206_2D_INVERT_WORDS)) {
            struct ExecBase* SysBase = card->exec;
            ObtainSemaphore(&card->engine_lock);
            if (card->gr_ready && card->invert_ready) {
                result = submitP96Graphics(card, packet, GM206_2D_INVERT_WORDS, NULL);
            }
            ReleaseSemaphore(&card->engine_lock);
        }
    }

    // Inversion is not idempotent. Retry only when no GPU work was published.
    if (result == GM206_NOT_SUBMITTED) {
        waitBlitter(board);
        board->InvertRectDefault(board, ri, x, y, width, height, mask, format);
    }
}

static void blitTemplate(struct BoardInfo* board asm("a0"), struct RenderInfo* ri asm("a1"),
    struct Template* tm asm("a2"), WORD x asm("d0"), WORD y asm("d1"), WORD width asm("d2"),
    WORD height asm("d3"), UBYTE mask asm("d4"), RGBFTYPE format asm("d7"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    struct Gm206Surface dst;
    BOOL drawn = FALSE;

    // Avoid a synchronous push for small transfers. On a slow link the
    // fixed submit cost can exceed the time of the CPU template loop.
    const unsigned min_pixels = 640;
    if (tm && tm->Memory && tm->BytesPerRow > 0 && tm->DrawMode <= 1 && mask == 255 &&
        x >= 0 && width > 0 && height > 0 && (unsigned)width * height >= min_pixels &&
        (tm->DrawMode || format != RGBFB_B8G8R8A8 || (tm->FgPen & 0xff) == 0xff) &&
        drawingSurface(card, ri, format, y, height, &dst)) {
        ULONG source_offset = (ULONG)tm->Memory - (ULONG)board->MemoryBase;
        // P96 may also pass sources in VRAM. Keep that case in its original path.
        if (source_offset >= board->MemorySize) {
            struct ExecBase* SysBase = card->exec;
            ObtainSemaphore(&card->engine_lock);
            if (card->gr_ready && card->mono_ready) {
                const struct Gm206MonoTemplate mono = {tm->Memory, tm->BytesPerRow, tm->XOffset,
                    tm->FgPen, tm->BgPen, tm->DrawMode != 0};
                struct Gm206Rect rect = {x, y, width, height};
                size_t used = encodeGm206Mono(&dst, rect, &mono, card->batch_words, GM206_GR_PUSH_WORDS - 7);
                if (used) {
                    BOOL queued = FALSE;
                    enum Gm206Submit status = submitP96Graphics(card, card->batch_words, used, &queued);
                    drawn = queued || status == GM206_COMPLETED;
                }
            }
            ReleaseSemaphore(&card->engine_lock);
        }
    }
    if (!drawn) {
        waitBlitter(board);
        board->BlitTemplateDefault(board, ri, tm, x, y, width, height, mask, format);
    }
}

static void blitPattern(struct BoardInfo* board asm("a0"), struct RenderInfo* ri asm("a1"),
    struct Pattern* pattern asm("a2"), WORD x asm("d0"), WORD y asm("d1"), WORD width asm("d2"),
    WORD height asm("d3"), UBYTE mask asm("d4"), RGBFTYPE format asm("d7"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    struct Gm206Surface dst;
    enum Gm206Submit status = GM206_NOT_SUBMITTED;
    const unsigned min_pixels = 640;

    if (pattern && pattern->Memory && !(pattern->DrawMode & ~(JAM2 | INVERSVID)) && mask == 255 &&
        x >= 0 && width > 0 && height > 0 && (unsigned)width * height >= min_pixels &&
        ((pattern->DrawMode & JAM2) || format != RGBFB_B8G8R8A8 || (pattern->FgPen & 0xff) == 0xff) &&
        drawingSurface(card, ri, format, y, height, &dst)) {
        ULONG source_offset = (ULONG)pattern->Memory - (ULONG)board->MemoryBase;
        if (source_offset >= board->MemorySize) {
            struct ExecBase* SysBase = card->exec;
            const struct Gm206MonoPattern mono = {
                .bits = pattern->Memory, .height_log2 = pattern->Size,
                .x_offset = pattern->XOffset, .y_offset = pattern->YOffset,
                .foreground = pattern->FgPen, .background = pattern->BgPen,
                .opaque = (pattern->DrawMode & JAM2) != 0,
                .inverse = (pattern->DrawMode & INVERSVID) != 0
            };
            const struct Gm206Rect rect = {x, y, width, height};

            ObtainSemaphore(&card->engine_lock);
            if (card->gr_ready && card->mono_ready) {
                size_t used = encodeGm206Pattern(&dst, rect, &mono, card->batch_words, GM206_GR_PUSH_WORDS - 7);
                if (used) {
                    status = submitP96Graphics(card, card->batch_words, used, NULL);
                }
            }
            ReleaseSemaphore(&card->engine_lock);
        }
    }

    if (status == GM206_NOT_SUBMITTED) {
        waitBlitter(board);
        board->BlitPatternDefault(board, ri, pattern, x, y, width, height, mask, format);
    }
}

static enum Gm206Submit copyOverlappingViews(struct Gm206Card* card,
    const struct Gm206Surface* src, const struct Gm206Surface* dst,
    struct Gm206Rect rect, unsigned dx, unsigned dy)
{
    // Both RenderInfos describe views into the P96 pixel aperture. 902D can
    // order overlapping reads and writes when they share one surface origin.
    unsigned src_offset = src->address & 255;
    unsigned dst_offset = dst->address & 255;
    uint64_t origin = src->address - src_offset;
    unsigned shift = src->format == GM206_R5G6B5 ? 1 : 2;

    if (origin != dst->address - dst_offset || origin < card->channel.pixels ||
        src->pitch != dst->pitch || ((src_offset | dst_offset) & ((1u << shift) - 1))) {
        return GM206_NOT_SUBMITTED;
    }

    unsigned sx = rect.x + (src_offset >> shift);
    dx += dst_offset >> shift;
    if (sx + rect.width > src->width || dx + rect.width > dst->width ||
        sx >= dx + rect.width || dx >= sx + rect.width ||
        rect.y >= dy + rect.height || dy >= (unsigned)rect.y + rect.height) {
        return GM206_NOT_SUBMITTED;
    }

    struct Gm206Surface view = *src;
    view.address = origin;
    view.bytes += src_offset;
    if (dst->height > view.height) {
        view.height = dst->height;
    }

    rect.x = sx;
    waitCopyEngine(card);
    return copyOverlap(card, &view, &view, rect, dx, dy, false);
}

static BOOL copyPixels(struct Gm206Card* card, struct RenderInfo* source, struct RenderInfo* destination,
    WORD sx, WORD sy, WORD dx, WORD dy, WORD width, WORD height, RGBFTYPE format)
{
    struct Gm206Surface src, dst;
    if (sx < 0 || dx < 0 || width <= 0 || !drawingSurface(card, source, format, sy, height, &src) ||
        !drawingSurface(card, destination, format, dy, height, &dst)) {
        return FALSE;
    }

    struct ExecBase* SysBase = card->exec;
    const struct Gm206Rect rect = {.x = sx, .y = sy, .width = width, .height = height};
    enum Gm206Submit result = GM206_NOT_SUBMITTED;

    ObtainSemaphore(&card->engine_lock);
    if (card->async.p96_pending && card->gr_ready && card->overlap_ready) {
        uint32_t packet[GM206_2D_COPY_WORDS + 7];
        if (encodeGm206Copy(&src, &dst, rect, dx, dy, packet, GM206_2D_COPY_WORDS)) {
            result = submitP96Graphics(card, packet, GM206_2D_COPY_WORDS, NULL);
        }
    }
    if (result == GM206_NOT_SUBMITTED && card->async.count) {
        waitAsync(card, card->async.issued);
    }
    if (result == GM206_NOT_SUBMITTED && card->ce_ready) {
        // For small copies the shorter CE submission costs less than switching to 902D.
        ULONG transfer_bytes = (ULONG)width * height * (format == RGBFB_R5G6B5PC ? 2 : 4);
        if (card->gr_ready && card->overlap_ready && transfer_bytes >= 64 * 1024) {
            result = copyOverlappingViews(card, &src, &dst, rect, dx, dy);
        }
        if (result == GM206_NOT_SUBMITTED) {
            result = deferGm206CeCopy(&card->ce, &src, &dst, rect, dx, dy);
        }
    }
    ReleaseSemaphore(&card->engine_lock);
    return result != GM206_NOT_SUBMITTED;
}

static void blitRect(struct BoardInfo* board asm("a0"), struct RenderInfo* ri asm("a1"), WORD sx asm("d0"),
    WORD sy asm("d1"), WORD dx asm("d2"), WORD dy asm("d3"), WORD width asm("d4"), WORD height asm("d5"),
    UBYTE mask asm("d6"), RGBFTYPE format asm("d7"))
{
    if (mask != 255 || !copyPixels((APTR)board->CardData[0], ri, ri, sx, sy, dx, dy, width, height, format)) {
        waitBlitter(board);
        board->BlitRectDefault(board, ri, sx, sy, dx, dy, width, height, mask, format);
    }
}

static BOOL copyMinterm(struct Gm206Card* card, struct RenderInfo* source, struct RenderInfo* destination,
    WORD sx, WORD sy, WORD dx, WORD dy, WORD width, WORD height, UBYTE minterm, RGBFTYPE format)
{
    // P96 handles the constant and destination-only cases itself. Some
    // 32-bit minterms also differ in how the software fallback treats alpha.
    if (!minterm || minterm == 5 || minterm == 10 || minterm >= 15 ||
        (format == RGBFB_B8G8R8A8 && minterm != 8)) {
        return FALSE;
    }

    struct Gm206Surface src, dst;
    if (sx < 0 || dx < 0 || width <= 0 ||
        !drawingSurface(card, source, format, sy, height, &src) ||
        !drawingSurface(card, destination, format, dy, height, &dst)) {
        return FALSE;
    }

    // Preserve the software path for complemented source reads from a
    // destination that overlaps the source.
    if (minterm == 3 && source->Memory == destination->Memory &&
        sx < (LONG)dx + width && dx < (LONG)sx + width &&
        sy < (LONG)dy + height && dy < (LONG)sy + height) {
        return FALSE;
    }

    uint32_t packet[GM206_2D_ROP_COPY_WORDS + 7];
    const struct Gm206Rect rect = {.x = sx, .y = sy, .width = width, .height = height};
    if (!encodeGm206RopCopy(&src, &dst, rect, dx, dy, minterm, packet, GM206_2D_ROP_COPY_WORDS)) {
        return FALSE;
    }

    struct ExecBase* SysBase = card->exec;
    enum Gm206Submit result = GM206_NOT_SUBMITTED;
    ObtainSemaphore(&card->engine_lock);
    if (card->gr_ready && card->overlap_ready && card->invert_ready) {
        result = submitP96Graphics(card, packet, GM206_2D_ROP_COPY_WORDS, NULL);
    }
    ReleaseSemaphore(&card->engine_lock);
    return result != GM206_NOT_SUBMITTED;
}

static void blitComplete(struct BoardInfo* board asm("a0"), struct RenderInfo* src asm("a1"),
    struct RenderInfo* dst asm("a2"), WORD sx asm("d0"), WORD sy asm("d1"), WORD dx asm("d2"), WORD dy asm("d3"),
    WORD width asm("d4"), WORD height asm("d5"), UBYTE op asm("d6"), RGBFTYPE format asm("d7"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    BOOL copied = op == 12 ? copyPixels(card, src, dst, sx, sy, dx, dy, width, height, format) :
        copyMinterm(card, src, dst, sx, sy, dx, dy, width, height, op, format);
    if (!copied) {
        waitBlitter(board);
        board->BlitRectNoMaskCompleteDefault(board, src, dst, sx, sy, dx, dy, width, height, op, format);
    }
}

BOOL initGm206Card(struct Gm206Card* card)
{
    struct BoardInfo* board = card->board;
    openEngines(card);
    board->CardData[0] = (ULONG)card;
    card->allocate = board->AllocCardMem;
    if (card->allocate) {
        board->AllocCardMem = allocate;
    }
    struct ExecBase* SysBase = card->exec;
    struct Library* rtg = OpenLibrary("rtg.library", 42);
    if (rtg) {
        card->allocate_abs = board->AllocCardMemAbs;
        if (card->allocate_abs) {
            board->AllocCardMemAbs = allocateAbsolute;
        }
        CloseLibrary(rtg);
    }
    board->SetGC = setGeometry;
    board->SetPanning = setPanning;
    board->SetDisplay = setDisplay;
    board->SetSwitch = setSwitch;
    if (card->ce_ready || card->invert_ready || card->mono_ready) {
        board->WaitBlitter = waitBlitter;
    }
    if (card->ce_ready) {
        board->BlitRect = blitRect;
        board->BlitRectNoMaskComplete = blitComplete;
    }
    if (card->fill_ready) {
        board->FillRect = fillRect;
    }
    board->ResolvePixelClock = resolveClock;
    board->GetPixelClock = getClock;
    if (card->invert_ready) {
        board->InvertRect = invertRect;
    }
    if (card->mono_ready) {
        board->BlitTemplate = blitTemplate;
        board->BlitPattern = blitPattern;
    }
    board->WaitVerticalSync = waitSync;
    board->GetVSyncState = syncState;
    card->selected = !(board->Flags & BIF_INDISPLAYCHAIN);
    board->MoniSwitch = card->selected;
    card->visible = TRUE;
    card->initialized = TRUE;
    publishEdid(card);
    return TRUE;
}

ULONG programTargetGm206(struct List* boards, const struct RenderInfo* surface)
{
    struct Gm206Card* card = renderingCard(boards, surface);

    return card && card->gr_ready ? 0x126 : 0;
}

static APTR allocateProgramMemory(struct Gm206Card* card, uint32_t size, uint32_t* address)
{
    struct BoardInfo* board = card->board;
    if (size > board->MemorySize || 255 > board->MemorySize - size ||
        !board->AllocCardMem || !board->FreeCardMem) {
        return NULL;
    }

    APTR storage = board->AllocCardMem(board, size + 255, FALSE, FALSE, 0, NULL, RGBFB_NONE);
    if (!storage) {
        return NULL;
    }
    ULONG offset = (ULONG)storage - (ULONG)board->MemoryBase;
    if (offset > board->MemorySize - size - 255) {
        board->FreeCardMem(board, storage);
        return NULL;
    }
    *address = (card->channel.pixels + offset + 255) & ~255UL;
    return storage;
}

static void uploadStage(struct Gm206Card* card, const struct NvidiaProgramStage* stage, uint32_t address)
{
    for (uint32_t i = 0; i < stage->size; i += 4) {
        const uint8_t* b = stage->image + i;
        uint32_t value = b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
        writeVram(card, address + i, value);
    }
}

struct NvidiaProgramHandle* createGm206Program(struct List* boards, const struct RenderInfo* surface,
    const void* data, ULONG bytes)
{
    struct Gm206Card* card = renderingCard(boards, surface);
    struct NvidiaProgram image;
    if (!card || !card->gr_ready || !readNvidiaProgram(data, bytes, &image)) {
        return NULL;
    }

    struct Gm206CompiledStage vs = {image.vertex.image, image.vertex.size, image.vertex.registers};
    struct Gm206CompiledStage fs = {image.fragment.image, image.fragment.size, image.fragment.registers};
    struct Gm206ProgramLayout layout;
    if (!layoutGm206Program(&vs, &fs, card->board->MemorySize, &layout)) {
        return NULL;
    }

    uint32_t vertex_cb = (layout.end + 255) & ~255UL;
    uint32_t fragment_cb = vertex_cb + ((image.vertex.uniform_bytes + 255) & ~255UL);
    uint64_t bytes_needed = (uint64_t)fragment_cb + ((image.fragment.uniform_bytes + 255) & ~255UL);
    if (vertex_cb < layout.end || fragment_cb < vertex_cb || bytes_needed > card->board->MemorySize) {
        return NULL;
    }

    struct ExecBase* SysBase = card->exec;
    struct NvidiaProgramHandle* program = AllocVec(sizeof(*program), MEMF_PUBLIC | MEMF_CLEAR);
    if (!program) {
        return NULL;
    }
    program->storage = allocateProgramMemory(card, bytes_needed, &program->base);
    if (!program->storage) {
        FreeVec(program);
        return NULL;
    }
    for (unsigned i = 0; i < image.symbol_count; ++i) {
        struct NvidiaProgramSymbol symbol;
        if (getNvidiaProgramSymbol(&image, i, &symbol) && symbol.kind == NVIDIA_SAMPLER) {
            uint32_t slot[2] = {symbol.vertex, symbol.fragment};
            for (unsigned stage = 0; stage < 2; ++stage) {
                if (slot[stage] != UINT32_MAX && program->sampler_count[stage] < slot[stage] + symbol.array_size) {
                    program->sampler_count[stage] = slot[stage] + symbol.array_size;
                }
            }
        }
    }
    // SPHv3 type 1 stores a four-component input mask per generic attribute.
    // Fetch through the highest consumed component, including holes before it.
    for (unsigned i = 0; i < 16; ++i) {
        unsigned mask = (vs.image[24 + i / 2] >> ((i % 2) * 4)) & 15;
        unsigned width = mask ? 32u - __builtin_clz(mask) : 0;
        program->attribute_words[i] = width;
        program->attribute_offset[i + 1] = program->attribute_offset[i] + width;
    }

    program->layout = layout;
    program->uniform[0] = program->base + vertex_cb;
    program->uniform[1] = program->base + fragment_cb;
    program->uniform_bytes[0] = image.vertex.uniform_bytes;
    program->uniform_bytes[1] = image.fragment.uniform_bytes;
    program->registers[0] = vs.registers;
    program->registers[1] = fs.registers;

    lockSynchronous(card);
    uploadStage(card, &image.vertex, program->base + layout.vertex);
    uploadStage(card, &image.fragment, program->base + layout.fragment);
    readVram(card, program->base + layout.fragment);
    program->next = card->programs;
    card->programs = program;
    ReleaseSemaphore(&card->engine_lock);
    return program;
}

void deleteGm206Program(struct List* boards, struct NvidiaProgramHandle* program)
{
    for (struct Node* node = boards->lh_Head; program && node->ln_Succ; node = node->ln_Succ) {
        struct Gm206Card* card = (APTR)node;
        struct ExecBase* SysBase = card->exec;

        lockSynchronous(card);
        struct NvidiaProgramHandle** entry = &card->programs;
        while (*entry && *entry != program) {
            entry = &(*entry)->next;
        }
        BOOL found = *entry != NULL;
        if (found) {
            *entry = program->next;
        }
        ReleaseSemaphore(&card->engine_lock);
        if (found) {
            card->board->FreeCardMem(card->board, program->storage);
            FreeVec(program);
            return;
        }
    }
}

static struct NvidiaVertexStream** vertexStreamSlot(struct Gm206Card* card, const struct NvidiaVertexStream* stream)
{
    struct NvidiaVertexStream** slot = &card->vertex_streams[((ULONG)stream >> 4) & 63];
    while (*slot && *slot != stream) {
        slot = &(*slot)->next;
    }
    return slot;
}

struct NvidiaVertexStream* createGm206VertexStream(struct List* boards, const struct RenderInfo* surface,
    const FLOAT* attributes, ULONG rows)
{
    struct Gm206Card* card = renderingCard(boards, surface);
    if (!card || !card->gr_ready || !attributes || !rows || rows > UINT32_MAX / 16 ||
        (ULONG)attributes > UINT32_MAX - (rows * 16 - 1)) {
        return NULL;
    }

    struct ExecBase* SysBase = card->exec;
    struct NvidiaVertexStream* stream = AllocVec(sizeof(*stream), MEMF_PUBLIC);
    if (!stream) {
        return NULL;
    }
    stream->storage = allocateProgramMemory(card, rows * 16, &stream->address);
    if (!stream->storage) {
        FreeVec(stream);
        return NULL;
    }
    stream->rows = rows;

    // The BAR and the vertex fetch engine both use little-endian words.
    // Copy raw IEEE bits, including signed zero and NaN payloads.
    volatile ULONG* dst = (volatile ULONG*)(card->bar1 + stream->address);
    for (ULONG i = 0; i < rows * 4; ++i) {
        ULONG bits;
        __builtin_memcpy(&bits, attributes + i, sizeof(bits));
        dst[i] = __builtin_bswap32(bits);
    }
    readVram(card, stream->address + rows * 16 - 4);

    lockSynchronous(card);
    struct NvidiaVertexStream** bucket = &card->vertex_streams[((ULONG)stream >> 4) & 63];
    stream->next = *bucket;
    *bucket = stream;
    ReleaseSemaphore(&card->engine_lock);
    return stream;
}

void deleteGm206VertexStream(struct List* boards, const struct NvidiaVertexStream* handle)
{
    for (struct Node* node = boards->lh_Head; handle && node->ln_Succ; node = node->ln_Succ) {
        struct Gm206Card* card = (APTR)node;
        struct ExecBase* SysBase = card->exec;
        lockSynchronous(card);
        struct NvidiaVertexStream** slot = vertexStreamSlot(card, handle);
        struct NvidiaVertexStream* stream = *slot;
        if (stream) {
            *slot = stream->next;
        }
        ReleaseSemaphore(&card->engine_lock);
        if (stream) {
            card->board->FreeCardMem(card->board, stream->storage);
            FreeVec(stream);
            return;
        }
    }
}

// B197 float formats, indexed by component count (zero disables the slot).
static const uint32_t vertex_formats[] = {0x38200040, 0x3a400000, 0x38800000, 0x38400000, 0x38200000};

static unsigned encodeAttributes(uint32_t* words, unsigned slots, uint64_t address,
    uint32_t bytes, unsigned stride, const struct NvidiaProgramHandle* packed)
{
    unsigned n = 0;
    words[n++] = 0x20100000u | (0x1160 >> 2);
    for (unsigned i = 0; i < 16; ++i) {
        unsigned width = i < slots ? (packed ? packed->attribute_words[i] : 4) : 0;
        unsigned offset = packed ? packed->attribute_offset[i] * 4u : i * 16u;
        words[n++] = vertex_formats[width] | (width ? offset << 7 : 0);
    }
    words[n++] = 0x20030000u | (0x1c00 >> 2);
    words[n++] = stride ? 0x1000u | stride : 0;
    words[n++] = address >> 32;
    words[n++] = address;
    uint64_t end = bytes ? address + bytes - 1 : address;
    words[n++] = 0x20020000u | (0x1f00 >> 2);
    words[n++] = end >> 32;
    words[n++] = end;
    return n;
}

const struct NvidiaMipImage* createGm206MipImage(struct List* boards, struct BoardInfo* board,
    UWORD width, UWORD height, UWORD levels)
{
    struct Gm206Card* card = findGm206Board(boards, board);
    struct Gm206MipLayout layout;
    if (!card || !card->gr_ready || !card->ce_ready || !layoutGm206MipChain(width, height, levels, &layout) ||
        layout.bytes + 511 > board->MemorySize || !board->AllocCardMem || !board->FreeCardMem) {
        return NULL;
    }

    struct ExecBase* SysBase = card->exec;
    struct Gm206MipImage* image = AllocVec(sizeof(*image), MEMF_PUBLIC | MEMF_CLEAR);
    if (!image) {
        return NULL;
    }
    image->storage = board->AllocCardMem(board, layout.bytes + 511, FALSE, FALSE, 0, NULL, RGBFB_NONE);
    if (!image->storage) {
        FreeVec(image);
        return NULL;
    }
    ULONG offset = (ULONG)image->storage - (ULONG)board->MemoryBase;
    if (offset > board->MemorySize - layout.bytes - 511) {
        board->FreeCardMem(board, image->storage);
        FreeVec(image);
        return NULL;
    }

    uint64_t address = card->channel.pixels + offset;
    unsigned padding = (512 - (address & 511)) & 511;
    image->address = address + padding;
    image->view.rgba = (UBYTE*)image->storage + padding;
    image->view.pitch = layout.levels[0].pitch;
    image->layout = layout;

    lockSynchronous(card);
    image->next = card->mip_images;
    card->mip_images = image;
    ReleaseSemaphore(&card->engine_lock);
    return &image->view;
}

static BOOL uploadMipLevel(struct Gm206Card* card, struct Gm206MipImage* image, unsigned level,
    const void* rgba, ULONG pitch)
{
    if (!rgba || level >= image->layout.count || !card->ce_ready) {
        return FALSE;
    }

    const struct Gm206MipLevel* mip = &image->layout.levels[level];
    ULONG offset = (ULONG)rgba - (ULONG)card->board->MemoryBase;
    uint64_t source_bytes = (uint64_t)pitch * mip->height;
    if (offset >= card->board->MemorySize || source_bytes > card->board->MemorySize - offset) {
        return FALSE;
    }

    struct Gm206Surface source = {card->channel.pixels + offset, source_bytes, pitch,
        mip->width, mip->height, GM206_A8R8G8B8};
    if (source.address < image->address + image->layout.bytes && image->address < source.address + source.bytes) {
        return FALSE;
    }

    uint64_t bytes = ((mip->height + 7u) & ~7u) * mip->pitch;
    struct Gm206Surface destination = {GM206_COLOR_VA + image->address + mip->offset, bytes, mip->pitch,
        mip->width, mip->height, GM206_A8R8G8B8};
    struct Gm206Queue* queue = &card->ce.queue;
    uint32_t seq = nextGm206Sequence(queue);
    uint32_t packet[32];
    size_t count = encodeGm206ColorTransfer(&source, &destination, false, queue->fence_va, seq, packet, 32);
    if (!count) {
        return FALSE;
    }

    // Drain posted writes to the staging surface before the copy engine reads it.
    readVram(card, (uint32_t)source.address & ~3UL);
    if (!finishDrawing(card, submitGm206Queue(queue, packet, count, seq))) {
        return FALSE;
    }
    image->uploaded |= 1u << level;
    return TRUE;
}

BOOL uploadGm206MipLevel(struct List* boards, const struct NvidiaMipImage* view, UWORD level,
    const void* rgba, ULONG pitch)
{
    for (struct Node* node = boards->lh_Head; view && node->ln_Succ; node = node->ln_Succ) {
        struct Gm206Card* card = (APTR)node;
        struct ExecBase* SysBase = card->exec;
        lockSynchronous(card);
        for (struct Gm206MipImage* image = card->mip_images; image; image = image->next) {
            if (&image->view == view) {
                BOOL ok = uploadMipLevel(card, image, level, rgba, pitch);
                ReleaseSemaphore(&card->engine_lock);
                return ok;
            }
        }
        ReleaseSemaphore(&card->engine_lock);
    }
    return FALSE;
}

void deleteGm206MipImage(struct List* boards, const struct NvidiaMipImage* view)
{
    for (struct Node* node = boards->lh_Head; view && node->ln_Succ; node = node->ln_Succ) {
        struct Gm206Card* card = (APTR)node;
        struct ExecBase* SysBase = card->exec;
        lockSynchronous(card);
        struct Gm206MipImage** slot = &card->mip_images;
        while (*slot && &(*slot)->view != view) {
            slot = &(*slot)->next;
        }
        struct Gm206MipImage* image = *slot;
        if (image) {
            *slot = image->next;
            card->valid_samplers = 0;
        }
        ReleaseSemaphore(&card->engine_lock);
        if (image) {
            card->board->FreeCardMem(card->board, image->storage);
            FreeVec(image);
            return;
        }
    }
}

/* Linked TIC/TSC indices are local to the descriptor pool, while the
 * compiler addresses a separate CB1 handle table in each shader stage. */
static BOOL describeSampler(struct Gm206Card* card, const struct NvidiaSampler2D* view,
    struct Gm206TextureDescriptor* descriptor)
{
    uint32_t offset = (ULONG)view->rgba - (ULONG)card->board->MemoryBase;
    bool mip_filter = view->min_filter >= 0x2700 && view->min_filter <= 0x2703;
    if (!view->rgba || offset >= card->board->MemorySize ||
        (!mip_filter && view->min_filter != 0x2600 && view->min_filter != 0x2601) ||
        (view->mag_filter != 0x2600 && view->mag_filter != 0x2601)) {
        return FALSE;
    }

    struct Gm206Texture texture = {
        .address = card->channel.pixels + offset, .bytes = card->board->MemorySize - offset,
        .width = view->width, .height = view->height, .pitch = view->pitch,
        .min_linear = view->min_filter & 1, .mag_linear = view->mag_filter == 0x2601
    };
    if (mip_filter) {
        struct Gm206MipImage* image = card->mip_images;
        while (image && image->view.rgba != view->rgba) {
            image = image->next;
        }
        if (!image || image->layout.levels[0].width != view->width || image->layout.levels[0].height != view->height ||
            image->view.pitch != view->pitch || image->uploaded != (1u << image->layout.count) - 1) {
            return FALSE;
        }
        texture.address = GM206_COLOR_VA + image->address;
        texture.bytes = image->layout.bytes;
        if (!describeGm206MipChain(&texture, image->layout.count, view->min_filter >= 0x2702, descriptor)) {
            return FALSE;
        }
    } else if (!describeGm206Texture(&texture, descriptor)) {
        return FALSE;
    }

    UWORD wrap[2] = {view->wrap_s, view->wrap_t};
    for (unsigned i = 0; i < 2; ++i) {
        unsigned field;
        switch (wrap[i]) {
            case 0x2901: field = 0; break; /* GL_REPEAT */
            case 0x8370: field = 1; break; /* GL_MIRRORED_REPEAT */
            case 0x812f: field = 2; break; /* GL_CLAMP_TO_EDGE */
            default: return FALSE;
        }
        descriptor->sampler[0] |= field << (3 * i);
    }
    return TRUE;
}

static BOOL sameSampler(const struct NvidiaSampler2D* a, const struct NvidiaSampler2D* b)
{
    return a->rgba == b->rgba && a->pitch == b->pitch && a->width == b->width && a->height == b->height &&
        a->wrap_s == b->wrap_s && a->wrap_t == b->wrap_t &&
        a->min_filter == b->min_filter && a->mag_filter == b->mag_filter;
}

static BOOL bindSamplers(struct Gm206Card* card, const struct NvidiaProgramHandle* program,
    const struct NvidiaProgramSamplers* samplers, struct Gm206UniformBinding* uniforms, unsigned* count)
{
    if (!samplers) {
        return !program->sampler_count[0] && !program->sampler_count[1];
    }
    const struct NvidiaSampler2D* views[2] = {samplers->vertex, samplers->fragment};
    unsigned sizes[2] = {samplers->vertex_count, samplers->fragment_count};
    struct Gm206GrContext* ctx = &card->gr_context;

    for (unsigned stage = 0; stage < 2; ++stage) {
        unsigned size = sizes[stage];
        if (size != program->sampler_count[stage] || size > 16 || (size && !views[stage])) {
            return FALSE;
        }
        unsigned handles = stage ? FRAGMENT_HANDLES : VERTEX_HANDLES;
        for (unsigned i = 0; i < size; ++i) {
            unsigned index = 16 * stage + i;
            uint32_t bit = UINT32_C(1) << index;
            const struct NvidiaSampler2D* view = &views[stage][i];
            if ((card->valid_samplers & bit) && sameSampler(view, &card->sampler_views[index])) {
                continue;
            }
            struct Gm206TextureDescriptor descriptor;
            if (!describeSampler(card, view, &descriptor)) {
                return FALSE;
            }
            for (unsigned j = 0; j < 8; ++j) {
                writeVram(card, ctx->scratch + PROGRAM_IMAGES + 32 * index + 4 * j, descriptor.image[j]);
                writeVram(card, ctx->scratch + PROGRAM_SAMPLERS + 32 * index + 4 * j, descriptor.sampler[j]);
            }
            writeVram(card, ctx->scratch + handles + 4 * i, index);
            card->sampler_views[index] = *view;
            card->valid_samplers |= bit;
        }
        if (size) {
            uniforms[(*count)++] = (struct Gm206UniformBinding){ctx->scratch_va + handles, 256, 1,
                stage ? GM206_FRAGMENT_STAGE : GM206_VERTEX_STAGE};
        }
    }
    return TRUE;
}

static inline __attribute__((always_inline)) void copyVertexColumn(ULONG* output, const FLOAT* input,
    unsigned rows, unsigned input_stride, unsigned output_stride, unsigned width)
{
    for (unsigned row = 0; row < rows; ++row) {
        const FLOAT* src = input + row * input_stride;
        ULONG* dst = output + row * output_stride;

        dst[0] = __builtin_bswap32(floatBits(src[0]));
        if (width >= 2) {
            dst[1] = __builtin_bswap32(floatBits(src[1]));
        }
        if (width >= 3) {
            dst[2] = __builtin_bswap32(floatBits(src[2]));
        }
        if (width >= 4) {
            dst[3] = __builtin_bswap32(floatBits(src[3]));
        }
    }
}

static void copyPackedVertices(ULONG* output, const struct NvidiaProgramDraw* draw,
    const struct NvidiaProgramHandle* program)
{
    unsigned input_stride = 4 * draw->slots;
    unsigned output_stride = program->attribute_offset[draw->slots];

    // The shader layout is invariant across all vertices in the draw.
    for (unsigned slot = 0; slot < draw->slots; ++slot) {
        const FLOAT* src = draw->attributes + 4 * slot;
        ULONG* dst = output + program->attribute_offset[slot];

        switch (program->attribute_words[slot]) {
            case 4:
                copyVertexColumn(dst, src, draw->vertices, input_stride, output_stride, 4);
                break;
            case 3:
                copyVertexColumn(dst, src, draw->vertices, input_stride, output_stride, 3);
                break;
            case 2:
                copyVertexColumn(dst, src, draw->vertices, input_stride, output_stride, 2);
                break;
            case 1:
                copyVertexColumn(dst, src, draw->vertices, input_stride, output_stride, 1);
                break;
        }
    }
}

static BOOL submitProgram(struct Gm206Card* card, const struct NvidiaProgramDraw* draw,
    const struct Gm206Surface* tiled, struct Gm206Rect rect, struct Gm206GrState* gr,
    const struct NvidiaProgramSamplers* samplers)
{
    struct NvidiaProgramHandle* program = card->programs;
    while (program && program != draw->program) {
        program = program->next;
    }
    if (!program || draw->slots > 16 || draw->primitive > 6 ||
        draw->vertex_uniform_bytes != program->uniform_bytes[0] ||
        draw->fragment_uniform_bytes != program->uniform_bytes[1] ||
        (draw->vertex_uniform_bytes && !draw->vertex_uniforms) ||
        (draw->fragment_uniform_bytes && !draw->fragment_uniforms)) {
        return FALSE;
    }
    if (!draw->vertices) {
        return TRUE;
    }

    struct Gm206UniformBinding uniforms[4];
    unsigned count = 0;
    if (!bindSamplers(card, program, samplers, uniforms, &count)) {
        return FALSE;
    }

    uint32_t binding[96];
    unsigned capacity = sizeof(binding) / sizeof(*binding);
    unsigned texture_words = 0;
    if (count) {
        texture_words = encodeGm206SamplerPools(card->gr_context.scratch_va + PROGRAM_IMAGES,
            card->gr_context.scratch_va + PROGRAM_SAMPLERS, binding, capacity);
        if (!texture_words) {
            return FALSE;
        }
    }

    unsigned stride = 16 * draw->slots;
    if (stride && (!draw->attributes || draw->vertices > card->board->MemorySize / stride)) {
        return FALSE;
    }
    unsigned packed_stride = 4u * program->attribute_offset[draw->slots];
    bool packed = card->vertex_data && packed_stride < stride && draw->vertices * packed_stride <= card->vertex_bytes;
    if (packed) {
        stride = packed_stride;
    }
    uint32_t bytes = draw->vertices * stride;
    uint64_t stream = card->gr_context.scratch_va + VERTEX_DATA;
    uint32_t physical = card->gr_context.scratch + VERTEX_DATA;
    APTR larger = NULL;
    if (bytes > (card->vertex_data ? card->vertex_bytes : VERTEX_BYTES)) {
        larger = allocateProgramMemory(card, bytes, &physical);
        if (!larger) {
            return FALSE;
        }
        stream = physical;
    }

    const ULONG* values[2] = {draw->vertex_uniforms, draw->fragment_uniforms};
    for (unsigned stage = 0; stage < 2; ++stage) {
        unsigned size = program->uniform_bytes[stage];
        if (size) {
            uniforms[count++] = (struct Gm206UniformBinding){program->uniform[stage],
                (size + 255) & ~255UL, 0, stage ? GM206_FRAGMENT_STAGE : GM206_VERTEX_STAGE};
            for (unsigned i = 0; i < size / 4; ++i) {
                writeVram(card, program->uniform[stage] + 4*i, values[stage][i]);
            }
        }
    }

    unsigned n = encodeGm206ProgramBinding(&program->layout, program->base, program->registers[0],
        program->registers[1], draw->primitive == 0, uniforms, count, binding + texture_words, capacity - texture_words);
    if (n) {
        n += texture_words;
    }
    gr->program_binding = binding;
    gr->program_words = n + encodeAttributes(binding + n, draw->slots, stream, bytes, stride, packed ? program : NULL);
    gr->program_stride = stride;
    gr->primitive = draw->primitive;

    uint32_t viewport[6];
    for (unsigned i = 0; i < 3; ++i) {
        viewport[i] = floatBits(draw->state->target.scale[i]);
        viewport[i+3] = floatBits(draw->state->target.translate[i]);
    }
    uint32_t packet[256], seq = nextGm206Sequence(&card->gr_queue);
    size_t words = n ? encodeGm206TiledTriangles(tiled, rect, gr, viewport, program->base, stream,
        draw->vertices, card->gr_queue.fence_va, seq, packet, 256) : 0;
    BOOL ok = FALSE;
    if (words) {
        BOOL dma = card->vertex_data && !larger && bytes;
        if (dma && packed) {
            copyPackedVertices(card->vertex_data, draw, program);
        } else if (dma) {
            const FLOAT* input = draw->attributes;
            const FLOAT* end = input + bytes / sizeof(*input);
            ULONG* output = card->vertex_data;
            while (input != end) {
                *output++ = __builtin_bswap32(floatBits(*input++));
            }
        } else {
            for (unsigned i = 0; i < bytes / 4; ++i) {
                writeVram(card, physical + 4*i, floatBits(draw->attributes[i]));
            }
        }
        struct ExecBase* SysBase = card->exec;
        ULONG prepared = bytes;
        if (dma) {
            CachePreDMA(card->vertex_data, &prepared, DMA_ReadFromRAM);
        }
        readVram(card, program->base + program->layout.vertex);
        if (prepared == bytes) {
            ok = completeGraphics(card, submitGm206Queue(&card->gr_queue, packet, words, seq));
        }
        if (dma) {
            CachePostDMA(card->vertex_data, &prepared, DMA_ReadFromRAM);
        }
    }
    if (larger) {
        card->board->FreeCardMem(card->board, larger);
    }
    return ok;
}

BOOL drawGm206Program(struct List* boards, const struct NvidiaProgramDraw* draw,
    const struct NvidiaProgramSamplers* samplers, const struct NvidiaStencilState* stencil)
{
    if (!draw || !draw->state || !draw->program) {
        return FALSE;
    }
    struct Gm206Card* card = renderingCard(boards, draw->state->target.surface);
    if (!card) {
        return FALSE;
    }
    struct G84RenderCommand command = {.state = draw->state, .operation = NVIDIA_RENDER_DRAW};
    struct ExecBase* SysBase = card->exec;
    lockSynchronous(card);
    BOOL ok = card->gr_ready && card->ce_ready && renderCommand(card, &command, draw, samplers, stencil, NULL);
    if (!ok) {
        card->valid_samplers = 0;
    }
    ReleaseSemaphore(&card->engine_lock);
    return ok;
}

/* The graphics VM maps the entire stream to owned PCI DMA memory. Each member
 * gets immutable, disjoint slices until the one queue completion. */
static BOOL batchSlice(struct ProgramBatch* batch, ULONG align, ULONG size,
    ULONG** cpu, uint64_t* gpu)
{
    ULONG offset = (batch->used + align - 1) & ~(align - 1);

    if (offset > batch->bytes || size > batch->bytes - offset) {
        return FALSE;
    }

    *cpu = (ULONG*)(batch->data + offset);
    *gpu = batch->va + offset;
    batch->used = offset + size;
    return TRUE;
}

static BOOL batchUniform(struct ProgramBatch* batch, const ULONG* data,
    ULONG bytes, unsigned stage, unsigned slot, struct Gm206UniformBinding* u)
{
    ULONG* words;
    uint64_t address;
    ULONG extent = (bytes + 255) & ~255UL;

    if (!data || !bytes || bytes > 65536 || (bytes & 3) ||
        !batchSlice(batch, 256, extent, &words, &address)) {
        return FALSE;
    }

    for (unsigned i = 0; i < bytes / 4; ++i) {
        words[i] = __builtin_bswap32(data[i]);
    }

    *u = (struct Gm206UniformBinding){address, extent, slot, stage};
    return TRUE;
}

static BOOL overlap(uint64_t a, uint64_t a_size, uint64_t b, uint64_t b_size)
{
    return a < b + b_size && b < a + a_size;
}

static BOOL samplesTarget(struct Gm206Card* card, const struct NvidiaSampler2D* view,
    const struct G84RenderState* state)
{
    // describeSampler has already validated image storage and ownership.
    uint64_t size = (uint64_t)view->pitch * view->height;
    if (view->min_filter >= 0x2700 && view->min_filter <= 0x2703) {
        struct Gm206MipImage* image = card->mip_images;
        while (image && image->view.rgba != view->rgba) {
            image = image->next;
        }
        if (!image) {
            return TRUE;
        }
        size = image->layout.bytes;
    }

    unsigned rows = (state->target.height + 7u) & ~7u;
    unsigned width = state->target.width;
    unsigned cpp = state->target.surface->RGBFormat == RGBFB_R5G6B5PC ? 2 : 4;
    ULONG pitch = (width * cpp + 63u) & ~63u;
    ULONG address = (ULONG)view->rgba;

    if (overlap(address, size, (ULONG)state->color, (uint64_t)rows * pitch) ||
        overlap(address, size, (ULONG)state->target.surface->Memory,
            (uint64_t)state->target.surface->BytesPerRow * state->target.height)) {
        return TRUE;
    }

    if (state->depth_bits) {
        pitch = (width * (state->depth_bits == 16 ? 2u : 4u) + 63u) & ~63u;
        return overlap(address, size, (ULONG)state->depth, (uint64_t)rows * pitch);
    }
    return FALSE;
}

static BOOL batchSamplers(struct Gm206Card* card, struct ProgramBatch* batch, const struct NvidiaProgramHandle* program,
    struct Gm206UniformBinding* uniforms, unsigned* count, uint32_t* binding, unsigned* words)
{
    const struct NvidiaProgramSamplers* samplers = batch->member->samplers;
    unsigned sizes[2] = {samplers ? samplers->vertex_count : 0, samplers ? samplers->fragment_count : 0};
    const struct NvidiaSampler2D* views[2] = {samplers ? samplers->vertex : NULL, samplers ? samplers->fragment : NULL};

    for (unsigned s = 0; s < 2; ++s) {
        if (sizes[s] != program->sampler_count[s] || sizes[s] > 16 || (sizes[s] && !views[s])) {
            return FALSE;
        }
    }

    if (!sizes[0] && !sizes[1]) {
        return TRUE;
    }

    ULONG *images, *filters;
    uint64_t image_va, filter_va;

    if (!batchSlice(batch, 512, 1024, &images, &image_va) ||
        !batchSlice(batch, 512, 1024, &filters, &filter_va)) {
        return FALSE;
    }

    for (unsigned s = 0; s < 2; ++s) {
        ULONG handles[16];

        for (unsigned i = 0; i < sizes[s]; ++i) {
            struct Gm206TextureDescriptor d;
            unsigned index = 16 * s + i;
            const struct NvidiaSampler2D* view = &views[s][i];
            if (!describeSampler(card, view, &d) || samplesTarget(card, view, batch->member->draw->state)) {
                return FALSE;
            }
            handles[i] = index;
            for (unsigned j = 0; j < 8; ++j) {
                images[8 * index + j] = __builtin_bswap32(d.image[j]);
                filters[8 * index + j] = __builtin_bswap32(d.sampler[j]);
            }
        }
        if (sizes[s]) {
            if (!batchUniform(batch, handles, 4 * sizes[s],
                s ? GM206_FRAGMENT_STAGE : GM206_VERTEX_STAGE, 1, &uniforms[*count])) {
                return FALSE;
            }
            ++*count;
        }
    }

    *words = encodeGm206SamplerPools(image_va, filter_va, binding, 96);
    return *words != 0;
}

/* Each active slot has its own B197 fetch stream. A transient slot is
 * packed once into batch-owned DMA scratch. Zero stride fetches one row
 * for every vertex, including indexed draws with a nonzero vertex ID. */
static unsigned bindVertexStreams(struct Gm206Card* card, struct ProgramBatch* batch,
    const struct NvidiaProgramDraw* draw, const struct NvidiaProgramHandle* program, uint32_t* words)
{
    words[0] = 0x20100000u | (0x1160 >> 2);
    unsigned n = 17;
    for (unsigned i = 0; i < 16; ++i) {
        unsigned width = i < draw->slots ? program->attribute_words[i] : 0;
        words[i + 1] = vertex_formats[width];
        if (!width) {
            continue;
        }

        const struct NvidiaVertexInput* input = &batch->inputs[i];
        uint64_t address;
        ULONG stride;
        if (input->stream) {
            const struct NvidiaVertexStream* stream = *vertexStreamSlot(card, input->stream);
            if (!stream || input->data || input->stride || input->first > stream->rows ||
                draw->vertices > stream->rows - input->first) {
                return 0;
            }
            address = stream->address + 16 * input->first;
            stride = 16;
        } else {
            if (!input->data || input->first || (input->stride & 3)) {
                return 0;
            }
            ULONG rows = input->stride ? draw->vertices : 1;
            uint64_t last = (uint64_t)(rows - 1) * input->stride + (ULONG)input->data + 4 * width - 1;
            ULONG* dst;
            if (last > UINT32_MAX || rows > batch->bytes / (4 * width) ||
                !batchSlice(batch, 4, rows * 4 * width, &dst, &address)) {
                return 0;
            }
            const UBYTE* src = (const UBYTE*)input->data;
            for (ULONG row = 0; row < rows; ++row) {
                for (unsigned k = 0; k < width; ++k) {
                    ULONG bits;
                    __builtin_memcpy(&bits, src + row * input->stride + k * 4, sizeof(bits));
                    *dst++ = __builtin_bswap32(bits);
                }
            }
            stride = input->stride ? width * 4 : 0;
        }

        uint64_t limit = address + (uint64_t)(draw->vertices - 1) * stride + width * 4 - 1;
        words[i + 1] |= i;
        words[n++] = 0x20030000u | ((0x1c00 + 16 * i) >> 2);
        words[n++] = 0x1000u | stride;
        words[n++] = address >> 32;
        words[n++] = address;
        words[n++] = 0x20020000u | ((0x1f00 + 8 * i) >> 2);
        words[n++] = limit >> 32;
        words[n++] = limit;
        batch->bound_streams |= 1u << i;
    }
    return n;
}

static BOOL appendProgram(struct Gm206Card* card, struct ProgramBatch* batch,
    const struct Gm206Surface* tiled, struct Gm206Rect rect, struct Gm206GrState* gr)
{
    const struct NvidiaProgramBatchDraw* member = batch->member;
    const struct NvidiaProgramDraw* draw = member->draw;
    struct NvidiaProgramHandle* program = card->programs;

    while (program && program != draw->program) {
        program = program->next;
    }
    if (!program || draw->slots > 16 || draw->primitive > 6 ||
        draw->vertex_uniform_bytes != program->uniform_bytes[0] ||
        draw->fragment_uniform_bytes != program->uniform_bytes[1] ||
        (batch->inputs ? draw->attributes != NULL :
            (draw->slots && (!draw->attributes || draw->vertices > UINT32_MAX / (16u * draw->slots))))) {
        return FALSE;
    }

    struct Gm206UniformBinding uniforms[4];
    unsigned count = 0, texture_words = 0;
    uint32_t interleaved_binding[96];
    uint32_t* binding = batch->inputs ? card->stream_words : interleaved_binding;
    if (!batchSamplers(card, batch, program, uniforms, &count, binding, &texture_words)) {
        return FALSE;
    }

    const ULONG* values[2] = {draw->vertex_uniforms, draw->fragment_uniforms};
    for (unsigned s = 0; s < 2; ++s) {
        if (program->uniform_bytes[s]) {
            if (!batchUniform(batch, values[s], program->uniform_bytes[s],
                s ? GM206_FRAGMENT_STAGE : GM206_VERTEX_STAGE, 0, &uniforms[count])) {
                return FALSE;
            }
            ++count;
        }
    }

    unsigned n = encodeGm206ProgramBinding(&program->layout, program->base, program->registers[0],
        program->registers[1], draw->primitive == 0, uniforms, count, binding + texture_words, 96 - texture_words);
    if (!n) {
        return FALSE;
    }
    n += texture_words;

    ULONG* cpu;
    uint64_t stream = 0;
    unsigned stride = 0;

    if (batch->inputs) {
        unsigned words = bindVertexStreams(card, batch, draw, program, binding + n);
        if (!words) {
            return FALSE;
        }
        n += words;
    } else {
        stride = 4u * program->attribute_offset[draw->slots];
        ULONG bytes = draw->vertices * stride;
        if (!batchSlice(batch, 4, bytes, &cpu, &stream)) {
            return FALSE;
        }
        if (bytes) {
            copyPackedVertices(cpu, draw, program);
        }
        n += encodeAttributes(binding + n, draw->slots, stream, bytes, stride, program);
    }

    struct Gm206IndexBuffer indices = {0};
    if (member->indices) {
        if (member->index_count > batch->bytes / 2 ||
            !batchSlice(batch, 4, member->index_count * 2, &cpu, &indices.address)) {
            return FALSE;
        }

        UWORD* output = (UWORD*)cpu;
        for (ULONG i = 0; i < member->index_count; ++i) {
            UWORD index = member->indices[i];
            if (index >= draw->vertices) {
                return FALSE;
            }
            output[i] = __builtin_bswap16(index);
        }

        indices.count = member->index_count;
        indices.bytes = 2 * member->index_count;
        indices.max_index = draw->vertices > 65536 ? 65535 : draw->vertices - 1;
        indices.vertex_id_base = member->vertex_id_base;
        indices.element_bytes = 2;
        gr->indices = &indices;
    } else {
        gr->array_id_base = member->vertex_id_base;
    }

    gr->program_binding = binding;
    gr->program_words = n;
    gr->program_stride = stride;
    gr->primitive = draw->primitive;
    uint32_t viewport[6];
    for (unsigned i = 0; i < 3; ++i) {
        viewport[i] = floatBits(draw->state->target.scale[i]);
        viewport[i + 3] = floatBits(draw->state->target.translate[i]);
    }

    return appendGm206Draw(&batch->push, tiled, rect, gr, viewport, program->base, stream, draw->vertices);
}

static BOOL sameTarget(const struct G84RenderState* a, const struct G84RenderState* b)
{
    const struct RenderInfo* src = a->target.surface;
    const struct RenderInfo* dst = b->target.surface;

    return src && dst && src->Memory == dst->Memory && src->BytesPerRow == dst->BytesPerRow &&
        src->RGBFormat == dst->RGBFormat && a->target.width == b->target.width &&
        a->target.height == b->target.height && a->color == b->color && a->depth == b->depth &&
        a->depth_bits == b->depth_bits;
}

// Called with engine_lock held until the prepared packet is published or discarded.
static LONG selectAsyncSlot(struct Gm206Card* card, struct NvidiaBatchFence* fence, unsigned* slot)
{
    struct AsyncRing* ring = &card->async;
    if (ring->failed || ring->issued == UINT64_MAX || !ring->data) {
        return NVIDIA_QUEUE_REJECTED;
    }
    reapAsync(card);
    if (ring->count == ASYNC_SLOTS) {
        setFence(fence, card, ring->completed + 1);
        return NVIDIA_QUEUE_BUSY;
    }
    *slot = (ring->head + ring->count) % ASYNC_SLOTS;
    return NVIDIA_QUEUE_ACCEPTED;
}

static ULONG stageAsyncCommands(UBYTE* data, ULONG capacity, ULONG used, const uint32_t* words,
    unsigned count, ULONG* offset)
{
    if (!count || count > GM206_GR_PUSH_WORDS || used > capacity || used > UINT32_MAX - 63) {
        return 0;
    }

    ULONG aligned = (used + 63) & ~63u;
    if (aligned > capacity || count > (capacity - aligned) / sizeof(uint32_t)) {
        return 0;
    }

    uint32_t* dest = (uint32_t*)(data + aligned);
    for (unsigned i = 0; i < count; ++i) {
        dest[i] = __builtin_bswap32(words[i]);
    }

    *offset = aligned;
    return aligned + count * sizeof(*dest);
}

static LONG publishAsyncPacket(struct Gm206Card* card, unsigned slot, const struct Gm206DrawBatch* packet,
    ULONG dma_bytes, struct NvidiaBatchFence* fence)
{
    struct ExecBase* SysBase = card->exec;
    struct AsyncRing* ring = &card->async;
    struct AsyncSlot* next = &ring->slots[slot];
    ULONG base = slot * VERTEX_BYTES;
    UBYTE* data = ring->data + base;
    ULONG offset = 0;
    ULONG end = stageAsyncCommands(data, VERTEX_BYTES, dma_bytes, packet->words, packet->used, &offset);
    ULONG prepared = end ? end : dma_bytes;
    uint32_t signal = card->gr_queue.fence + asyncFenceOffset(slot);
    BOOL queued = FALSE;

    if (prepared) {
        CachePreDMA(data, &prepared, DMA_ReadFromRAM);
        if (end && prepared != end) {
            CachePostDMA(data, &prepared, DMA_ReadFromRAM);
            end = 0;
            prepared = dma_bytes;
            if (prepared) {
                CachePreDMA(data, &prepared, DMA_ReadFromRAM);
            }
        }
    }

    if (end) {
        queued = enqueueGm206MappedPacket(&card->gr_queue, &next->packet, ring->va + base + offset,
            signal, packet->used, packet->sequence);
    } else if (prepared == dma_bytes) {
        ULONG vram = asyncPacketOffset(card, slot);
        queued = enqueueGm206Packet(&card->gr_queue, &next->packet, card->gr_context.scratch + vram,
            card->gr_context.scratch_va + vram, signal, packet->words, packet->used, packet->sequence);
    }

    if (!queued) {
        if (end || dma_bytes) {
            CachePostDMA(data, &prepared, DMA_ReadFromRAM);
        }
        return NVIDIA_QUEUE_REJECTED;
    }

    ++ring->count;
    next->used = prepared;
    setFence(fence, card, ++ring->issued);
    return NVIDIA_QUEUE_ACCEPTED;
}

// P96 calls WaitBlitter before accessing the destination from the CPU. GR
// packets retire in order, while a preceding CE operation must finish before
// 902D can touch its result.
static enum Gm206Submit submitP96Graphics(struct Gm206Card* card, uint32_t* packet, unsigned count, BOOL* queued)
{
    waitCopyEngine(card);
    struct AsyncRing* ring = &card->async;
    struct NvidiaBatchFence fence;
    unsigned slot;
    LONG result = selectAsyncSlot(card, &fence, &slot);
    if (result == NVIDIA_QUEUE_BUSY) {
        waitAsync(card, ring->completed + 1);
        result = selectAsyncSlot(card, &fence, &slot);
    }

    if (result == NVIDIA_QUEUE_ACCEPTED) {
        struct Gm206Queue* queue = &card->gr_queue;
        packet[count] = 0x20010000 | (GM206_2D_SUBCHANNEL << 13) | (0x110 >> 2);
        packet[count + 1] = 0;
        struct Gm206DrawBatch push = {.words = packet, .capacity = count + 7, .used = count + 2,
            .fence = queue->fence_va + asyncFenceOffset(slot), .sequence = nextGm206Sequence(queue)};
        if (finishQueuedGm206DrawBatch(&push) &&
            publishAsyncPacket(card, slot, &push, 0, &fence) == NVIDIA_QUEUE_ACCEPTED) {
            ring->p96_ticket = ring->issued;
            ring->p96_pending = TRUE;
            if (queued) {
                *queued = TRUE;
            }
            return GM206_IN_FLIGHT;
        }
    }

    if (ring->count) {
        waitAsync(card, ring->issued);
    }
    return card->gr_ready ? submitGraphics2d(card, packet, count) : GM206_NOT_SUBMITTED;
}

// Size the same per-draw staging used by appendProgram for an exceptional
// synchronous draw. Keep vertex IDs, native indices and stream offsets intact.
static BOOL singleRasterBytes(struct Gm206Card* card, const struct NvidiaStreamBatchDraw* item, ULONG* bytes)
{
    const struct NvidiaProgramDraw* draw = item->command.draw;
    struct NvidiaProgramHandle* program = card->programs;
    while (program && program != draw->program) {
        program = program->next;
    }
    if (!program || draw->slots > 16) {
        return FALSE;
    }

    uint64_t size = (program->sampler_count[0] || program->sampler_count[1]) ? 2048 : 0;
    for (unsigned s = 0; s < 2; ++s) {
        if (program->sampler_count[s]) {
            size += 256;
        }
        size += (program->uniform_bytes[s] + 255UL) & ~255UL;
    }
    if (item->inputs) {
        for (unsigned i = 0; i < draw->slots; ++i) {
            if (!item->inputs[i].stream) {
                ULONG rows = item->inputs[i].stride ? draw->vertices : 1;
                size += (uint64_t)rows * 4 * program->attribute_words[i];
            }
        }
    } else {
        size += (uint64_t)draw->vertices * 4 * program->attribute_offset[draw->slots];
    }
    size += (uint64_t)item->command.index_count * 2;
    if (size > UINT32_MAX - 511) {
        return FALSE;
    }
    *bytes = (ULONG)size;
    return TRUE;
}

static LONG drawBatch(struct List* boards, const struct NvidiaProgramBatchDraw* draws,
    const struct NvidiaStreamBatchDraw* streamed, ULONG count, struct NvidiaBatchFence* fence,
    const struct NvidiaRasterState* const* raster)
{
    if (streamed) {
        draws = &streamed[0].command;
    }
    if (!count || count > NVIDIA_PROGRAM_BATCH_MAX || !draws || !draws[0].draw || !draws[0].draw->state) {
        return NVIDIA_BATCH_REJECTED;
    }
    if (raster) {
        for (ULONG i = 0; i < count; ++i) {
            const struct NvidiaRasterState* state = raster[i];
            if (state && (state->size < sizeof(*state) || (state->front_face != 0x900 && state->front_face != 0x901) ||
                    (state->cull_face && state->cull_face != 0x404 && state->cull_face != 0x405 && state->cull_face != 0x408))) {
                return NVIDIA_BATCH_REJECTED;
            }
        }
    }
    const struct G84RenderState* target = draws[0].draw->state;
    struct Gm206Card* card = renderingCard(boards, target->target.surface);
    if (!card) {
        return NVIDIA_BATCH_REJECTED;
    }

    struct ExecBase* SysBase = card->exec;
    if (fence) {
        ObtainSemaphore(&card->engine_lock);
        waitCopyEngine(card);
    } else {
        lockSynchronous(card);
    }
    APTR temporary = NULL;
    LONG result = NVIDIA_BATCH_REJECTED;
    if (!card->gr_ready || !card->ce_ready || (!card->vertex_data && !(raster && !fence && count == 1))) {
        goto finished;
    }

    struct AsyncRing* ring = &card->async;
    unsigned slot = 0;
    if (fence) {
        result = selectAsyncSlot(card, fence, &slot);
        if (result != NVIDIA_QUEUE_ACCEPTED) {
            goto finished;
        }
        result = NVIDIA_QUEUE_REJECTED;
    }

    struct ProgramBatch batch = {
        .data = fence ? ring->data + slot * VERTEX_BYTES : (UBYTE*)card->vertex_data,
        .va = fence ? ring->va + slot * VERTEX_BYTES : card->gr_context.scratch_va + VERTEX_DATA,
        .bytes = fence ? VERTEX_BYTES : card->vertex_bytes, .push = {.words = card->batch_words, .capacity = GM206_GR_PUSH_WORDS,
        .legacy_front_face = card->gr_context.legacy_front_face,
        .fence = card->gr_queue.fence_va + (fence ? asyncFenceOffset(slot) : 0),
        .sequence = nextGm206Sequence(&card->gr_queue)}};
    if (raster && !fence && count == 1 && draws[0].draw->vertices) {
        ULONG size;
        if (!singleRasterBytes(card, &streamed[0], &size)) {
            goto finished;
        }
        if (!card->vertex_data || size > batch.bytes) {
            // Targets can exceed one ring slot. Use the same packet encoder
            // against P96-owned linear VRAM, held until completion or GR reset.
            uint32_t gpu;
            temporary = allocateProgramMemory(card, size + 511, &gpu);
            if (!temporary) {
                goto finished;
            }
            batch.va = ((uint64_t)gpu + 511) & ~UINT64_C(511);
            batch.data = (UBYTE*)card->board->MemoryBase + (uint32_t)(batch.va - card->channel.pixels);
            batch.bytes = size;
        }
    }
    for (ULONG i = 0; i < count; ++i) {
        const struct NvidiaProgramBatchDraw* member = streamed ? &streamed[i].command : &draws[i];
        const struct NvidiaProgramDraw* draw = member->draw;
        if (!draw || !draw->state || !draw->program || !sameTarget(target, draw->state) ||
            (!!member->indices != !!member->index_count) || (member->index_count && !draw->vertices)) {
            goto finished;
        }

        if (draw->vertices) {
            const struct G84RenderCommand command = {.state = draw->state, .operation = NVIDIA_RENDER_DRAW};
            batch.member = member;
            batch.raster = raster ? raster[i] : NULL;
            batch.inputs = streamed ? streamed[i].inputs : NULL;
            if (!renderCommand(card, &command, draw, member->samplers, member->stencil, &batch)) {
                goto finished;
            }
        }
    }

    if (!batch.push.used) {
        if (fence) {
            setFence(fence, card, ring->issued);
        }
        result = NVIDIA_BATCH_COMPLETE;
        goto finished;
    }
    // A completed batch can release every referenced stream. Leave no
    // enabled stream pointing into an allocation that P96 can recycle.
    for (unsigned i = 0; batch.bound_streams; ++i) {
        if (batch.bound_streams & (1u << i)) {
            if (batch.push.capacity - batch.push.used < 2) {
                goto finished;
            }
            batch.push.words[batch.push.used++] = 0x20010000u | ((0x1c00 + 16 * i) >> 2);
            batch.push.words[batch.push.used++] = 0;
            batch.bound_streams &= ~(1u << i);
        }
    }
    size_t words = fence ? finishQueuedGm206DrawBatch(&batch.push) : finishGm206DrawBatch(&batch.push);
    if (!words) {
        goto finished;
    }

    ULONG prepared = batch.used;
    if (!fence && prepared && !temporary) {
        CachePreDMA(batch.data, &prepared, DMA_ReadFromRAM);
    }

    if (prepared == batch.used) {
        // Drain client BAR writes to programs and texture storage before the doorbell.
        readVram(card, card->gr_queue.fence);
        if (fence) {
            result = publishAsyncPacket(card, slot, &batch.push, prepared, fence);
            if (result == NVIDIA_QUEUE_ACCEPTED) {
                card->gr_context.legacy_front_face = batch.push.legacy_front_face;
                goto finished;
            }
        } else {
            enum Gm206Submit status = submitGm206Queue(&card->gr_queue, card->batch_words, words, batch.push.sequence);
            if (completeGraphics(card, status)) {
                card->gr_context.legacy_front_face = batch.push.legacy_front_face;
                result = NVIDIA_BATCH_COMPLETE;
            } else if (status != GM206_NOT_SUBMITTED) {
                result = NVIDIA_BATCH_FAILED;
            }
        }
    }

    if (!fence && batch.used && !temporary) {
        CachePostDMA(batch.data, &prepared, DMA_ReadFromRAM);
    }
finished:
    if (temporary) {
        card->board->FreeCardMem(card->board, temporary);
    }
    ReleaseSemaphore(&card->engine_lock);
    return result;
}

LONG drawGm206ProgramBatch(struct List* boards, const struct NvidiaProgramBatchDraw* draws, ULONG count)
{
    return drawBatch(boards, draws, NULL, count, NULL, NULL);
}

LONG drawGm206StreamBatch(struct List* boards, const struct NvidiaStreamBatchDraw* draws, ULONG count)
{
    return drawBatch(boards, NULL, draws, count, NULL, NULL);
}

LONG queueGm206StreamBatch(struct List* boards, const struct NvidiaStreamBatchDraw* draws, ULONG count,
    struct NvidiaBatchFence* fence)
{
    return fence ? drawBatch(boards, NULL, draws, count, fence, NULL) : NVIDIA_QUEUE_REJECTED;
}

LONG queueGm206Clear(struct List* boards, const struct G84RenderCommand* clear,
    const struct NvidiaStencilState* stencil, struct NvidiaBatchFence* fence)
{
    if (!clear || !clear->state || clear->operation != NVIDIA_RENDER_CLEAR || !fence) {
        return NVIDIA_QUEUE_REJECTED;
    }
    struct Gm206Card* card = renderingCard(boards, clear->state->target.surface);
    if (!card) {
        return NVIDIA_QUEUE_REJECTED;
    }

    struct ExecBase* SysBase = card->exec;
    ObtainSemaphore(&card->engine_lock);
    waitCopyEngine(card);
    unsigned slot;
    LONG result = NVIDIA_QUEUE_REJECTED;
    if (card->gr_ready && card->ce_ready) {
        result = selectAsyncSlot(card, fence, &slot);
    }
    if (result == NVIDIA_QUEUE_ACCEPTED) {
        struct ProgramBatch batch = {.push = {.words = card->batch_words, .capacity = GM206_GR_PUSH_WORDS,
            .fence = card->gr_queue.fence_va + asyncFenceOffset(slot), .sequence = nextGm206Sequence(&card->gr_queue)}};
        if (!renderCommand(card, clear, NULL, NULL, stencil, &batch)) {
            result = NVIDIA_QUEUE_REJECTED;
        } else if (!batch.push.used) {
            setFence(fence, card, card->async.issued);
        } else if (finishQueuedGm206DrawBatch(&batch.push)) {
            result = publishAsyncPacket(card, slot, &batch.push, 0, fence);
        } else {
            result = NVIDIA_QUEUE_REJECTED;
        }
    }
    ReleaseSemaphore(&card->engine_lock);
    return result;
}

LONG drawGm206RasterBatch(struct List* boards, const struct NvidiaStreamBatchDraw* draws, ULONG count,
    const struct NvidiaRasterState* const* raster, struct NvidiaBatchFence* fence)
{
    const struct NvidiaRasterState* legacy = NULL;
    if (!raster && !fence && count == 1) {
        raster = &legacy;
    }
    return drawBatch(boards, NULL, draws, count, fence, raster);
}
