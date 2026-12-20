/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_card.h"
#include "control.h"
#include "temperature.h"
#include "gm206_clock.h"
#include "gm206_link.h"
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
#include <dos/dostags.h>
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
#include <proto/Picasso96.h>
#include <proto/rtg3d.h>
#include <rtg3d/driver.h>
#include "gm206_dma.h"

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

enum { PROGRAM_BUCKETS = 64 };

struct NvidiaProgramHandle {
    struct NvidiaProgramHandle* next;
    APTR storage;
    uint32_t base, uniform[2], uniform_bytes[2], registers[2];
    UBYTE sampler_count[2];
    UWORD cube_slots[2];
    UBYTE attribute_words[16], attribute_offset[17];
    struct Gm206ProgramLayout layout;
};

struct Gm206MipImage {
    struct NvidiaMipImage view;
    struct Gm206MipImage* next;
    struct Gm206MipLayout layout;
    APTR storage;
    uint64_t address;
    unsigned faces;
    UWORD uploaded[6];
    BOOL depthRedOnly;
    RTG3DFence created;
    uint64_t after;
};

struct NvidiaVertexStream {
    struct NvidiaVertexStream* next;
    APTR storage;
    uint32_t address;
    ULONG rows;
};

enum { ASYNC_SLOTS = GM206_ASYNC_SLOTS, WIDE_SLOT_BYTES = GM206_WIDE_SLOT_BYTES };
enum { GM206_PACKET_TOO_LARGE = -100, GM206_UPLOAD_UNAVAILABLE = -101 };
enum {
    UPLOAD_UNAVAILABLE, UPLOAD_READER_PENDING, UPLOAD_COPY_PENDING,
    UPLOAD_GEOMETRY, UPLOAD_DMA, UPLOAD_ENQUEUE, UPLOAD_REASON_COUNT
};

_Static_assert((unsigned)ASYNC_SLOTS == (unsigned)GM206_UPLOAD_SLOTS, "Each graphics slot can have one upload");

struct AsyncSlot {
    struct Gm206PacketSlot packet;
    ULONG used;
};

struct AsyncRing {
    struct AsyncSlot slots[ASYNC_SLOTS];
    UBYTE* allocation;
    UBYTE* data;
    ULONG slot_bytes;
    uint64_t va, issued, completed, p96_ticket;
    unsigned head, count;
    BOOL failed, lost, disabled, p96_pending;
    struct NvidiaQueueFault fault;
};

struct Gm206Uploads {
    struct Gm206Queue queue;
    struct Gm206PacketSlot slots[GM206_UPLOAD_SLOTS];
    uint64_t readers[GM206_UPLOAD_SLOTS];
    unsigned head, count, engine;
    APTR orphan_plane;
    ULONG orphan_bytes;
    unsigned orphan_slot;
    BOOL ready;
};

struct Gm206Binding;

struct Gm206VertexLayout {
    uint32_t format;
    uint32_t one;
    unsigned component_bytes;
    unsigned supplied;
    unsigned fetched;
};

struct Gm206IndexSource {
    const UBYTE* values;
    ULONG lowest;
    unsigned width;
};

struct Gm206StagedVertices {
    const FLOAT* data;
    uint64_t address;
    ULONG rows, stride, shape, one;
};

struct Gm206StagedIndices {
    struct Gm206IndexSource source;
    uint64_t address;
    ULONG count, vertices;
};

struct Gm206StagedSlices {
    struct Gm206StagedVertices vertices[16];
    struct Gm206StagedIndices indices;
    UWORD validVertices;
    BOOL validIndices;
};

struct ProgramBatch {
    UBYTE* data;
    ULONG bytes;
    uint64_t va;
    struct Gm206DrawBatch push;
    const struct NvidiaProgramBatchDraw* member;
    const struct NvidiaVertexInput* inputs;
    const struct Gm206IndexSource* source_indices;
    struct Gm206StagedSlices* slices;
    const struct Gm206VertexLayout* vertex_layouts;
    const struct NvidiaRasterState* raster;
    const struct Gm206MipImage* const (*mip_images)[16];
    ULONG pendingImageWrites;
    UWORD bound_streams;
    BOOL attribute_defaults;
    ULONG used;
};

struct ShaderCache {
    struct SignalSemaphore lock;
    struct List entries;
    ULONG bytes, limit, count;
};

static void trimShaderCache(struct ExecBase* SysBase, struct ShaderCache* cache, ULONG limit);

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
    struct NvidiaBlitCounts blits;
    struct Gm206Acr acr;
    struct Gm206Gr gr;
    struct Gm206GrContext gr_context;
    struct Gm206Queue gr_queue;
    struct Gm206GrConfig gr_config;
    struct Gm206Clocks initial_clocks;
    struct Gm206PerformanceLimits limits;
    struct Gm206VoltageTable voltage;
    struct Gm206VoltageMap voltage_map;
    struct Gm206Preos preos;
    struct Gm206VramRange ce_range, acr_range, gr_range;
    struct Gm206AcrSize acr_size;
    struct Gm206Blob gr_files[GM206_GR_FILE_COUNT];
    struct SignalSemaphore engine_lock;
    struct SignalSemaphore display_lock;
    struct ShaderCache shaders;
    struct Message monitor_start;
    struct Task* monitor;
    volatile BOOL palette_pending;
    struct DosLibrary* monitor_dos;
    unsigned heads, hotplug_lines, initialized_ports;
    BOOL cold_start;
    struct AsyncRing async;
    struct Gm206Uploads uploads;
    struct Gm206Binding* deferred_bindings;
    struct NvidiaProgramHandle* programs[PROGRAM_BUCKETS];
    struct Gm206MipImage* mip_images;
    struct NvidiaVertexStream* vertex_streams[64];
    // Shader binding, 16 attributes, and up to 16 independent stream bindings.
    uint32_t stream_words[96 + 2 + 17 + 16 * 7];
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
    unsigned bar1_size, vram_mib;
    UBYTE* vertex_allocation;
    ULONG* vertex_data;
    ULONG vertex_bytes;
    uint32_t batch_words[GM206_GR_DMA_PUSH_WORDS];
    BOOL enabled_master;
    unsigned restore_generation;
    struct NvidiaLinkCheck link;
    __typeof__(((struct BoardInfo*)0)->AllocCardMem) allocate;
    __typeof__(((struct BoardInfo*)0)->AllocCardMemAbs) allocate_abs;
    BOOL initialized, selected, visible;
    struct RTG3DProvider provider;
    struct Library* registry;
};

_Static_assert(offsetof(struct Gm206Card, node) == 0, "Card list nodes must be embedded at offset zero");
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

static BOOL useAperture(struct Gm206Card* card, const struct NvidiaAperture* aperture)
{
    if (card->output.display.registers.read32(&card->pci, 0x1704) != 0) {
        return FALSE;
    }

    card->bar1_size = aperture->size;
    card->bar1 = (UBYTE*)aperture->address;
    return TRUE;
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
    if (first < display->start + 2 * 65536 + GM206_HEAD_BYTES + 4096) {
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
    ring->slot_bytes = WIDE_SLOT_BYTES;
    ULONG bytes = ASYNC_SLOTS * ring->slot_bytes;
    UBYTE* data = allocateVertexStream(card, bytes, &bus, &ring->allocation);
    if (!data) {
        ring->slot_bytes = VERTEX_BYTES;
        bytes = ASYNC_SLOTS * ring->slot_bytes;
        data = allocateVertexStream(card, bytes, &bus, &ring->allocation);
    }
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

static BOOL stopUploadQueue(struct Gm206Card* card)
{
    struct Gm206Uploads* uploads = &card->uploads;
    uploads->ready = FALSE;
    return closeGm206CopyPackets(&uploads->queue, uploads->slots, GM206_UPLOAD_SLOTS,
        &uploads->head, &uploads->count, uploads->engine);
}

static void releaseUploadOrphan(struct Gm206Card* card)
{
    struct Gm206Uploads* uploads = &card->uploads;
    if (uploads->orphan_bytes) {
        struct ExecBase* SysBase = card->exec;
        CachePostDMA(card->async.data + uploads->orphan_slot * card->async.slot_bytes,
            &uploads->orphan_bytes, DMA_ReadFromRAM);
        uploads->orphan_bytes = 0;
        card->board->FreeCardMem(card->board, uploads->orphan_plane);
        uploads->orphan_plane = NULL;
    }
}

static BOOL openUploadQueue(struct Gm206Card* card)
{
    struct Gm206GrContext* context = &card->gr_context;
    struct Gm206Uploads* uploads = &card->uploads;
    struct Gm206CeRoute route;
    uint32_t owned = card->gr_queue.pmc_bit | card->gr_queue.pmc_restore | card->ce.queue.pmc_bit;

    if (!context->upload_entries_va || !findUnusedGm206Ce(&card->fifo, owned, &route)) {
        return FALSE;
    }

    uploads->engine = route.engine;
    struct Gm206Queue* queue = &uploads->queue;
    if (!openGm206Queue(queue, &card->fifo, &context->vm, context->upload_queue,
            context->upload_entries_va, route.runlist, route.pbdma, route.reset_bit, 0)) {
        stopUploadQueue(card);
        return FALSE;
    }

    enum { SOURCE = 0xff0, DEST = 0xff4 };
    const uint32_t value = 0x86b45ca7;
    uint32_t words[GM206_INPUT_UPLOAD_WORDS];
    uint32_t sequence = nextGm206Sequence(queue);

    writeVram(card, queue->fence + SOURCE, value);
    writeVram(card, queue->fence + DEST, 0);
    if (encodeGm206InputUpload(queue->fence_va + SOURCE, queue->fence_va + DEST, 4,
            queue->fence_va, sequence, words, GM206_INPUT_UPLOAD_WORDS) &&
        submitGm206Queue(queue, words, GM206_INPUT_COPY_WORDS, sequence) == GM206_COMPLETED &&
        readVram(card, queue->fence + DEST) == value) {
        return TRUE;
    }

    stopUploadQueue(card);
    return FALSE;
}

static void releaseAsyncHead(struct Gm206Card* card)
{
    struct ExecBase* SysBase = card->exec;
    struct AsyncRing* ring = &card->async;
    struct AsyncSlot* slot = &ring->slots[ring->head];
    if (slot->used) {
        CachePostDMA(ring->data + ring->head * ring->slot_bytes, &slot->used, DMA_ReadFromRAM);
    }
    ring->head = (ring->head + 1) % ASYNC_SLOTS;
    --ring->count;
}

static void reapAsync(struct Gm206Card* card)
{
    struct AsyncRing* ring = &card->async;
    if (ring->failed) {
        return;
    }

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

static void captureQueueFault(struct Gm206Card* card)
{
    struct NvidiaRegisters* io = &card->output.display.registers;
    struct NvidiaQueueFault* fault = &card->async.fault;

    fault->fifo = io->read32(io->context, 0x2100);
    fault->graphics = io->read32(io->context, 0x400100);
    fault->trap = io->read32(io->context, 0x400108);
    fault->status = io->read32(io->context, 0x400700);

    if (fault->graphics & 0x00100000) {
        fault->dataError = io->read32(io->context, 0x400110);
        fault->method = io->read32(io->context, 0x400704);
        fault->data = io->read32(io->context, 0x400708);
        fault->dataHigh = io->read32(io->context, 0x40070c);
    }

    // Ignore stale MMU records and channels belonging to other engines.
    uint32_t mask = io->read32(io->context, 0x259c);
    while (mask && mask != UINT32_MAX) {
        unsigned unit = __builtin_ctz(mask);
        uint32_t base = 0x2800 + 16 * unit;
        if (io->read32(io->context, base) == (card->gr_queue.instance >> 12)) {
            fault->units = 1u << unit;
            fault->addressLow = io->read32(io->context, base + 4);
            fault->addressHigh = io->read32(io->context, base + 8);
            fault->info = io->read32(io->context, base + 12);
            break;
        }
        mask &= mask - 1;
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
        if (elapsed >= 2000000) {
            card->gr_ready = FALSE;
            ring->failed = TRUE;
            captureQueueFault(card);
            if (abortGm206GrQueue(&card->gr_queue) && stopUploadQueue(card)) {
                ring->p96_pending = FALSE;
                while (ring->count) {
                    releaseAsyncHead(card);
                }
                releaseUploadOrphan(card);
            }
            break;
        }
        card->output.display.delay(card->output.display.timer, 20);
        elapsed += 20;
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

    ++card->blits.waits;
    if (!card->ce.count && !card->ce.queue.pending && !card->async.p96_pending) {
        return;
    }
    ++card->blits.pending;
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
        if (card->gr_ready) {
            card->uploads.ready = openUploadQueue(card);
        }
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
        if (size && display->size > (uint64_t)size + 2 * 65536 + GM206_HEAD_BYTES + 4096) {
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

static void reportProviderStage(struct Gm206Card* card, CONST_STRPTR stage);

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
            if (post != GM206_COLD_READY && post != GM206_COLD_ALREADY) {
                reportProviderStage(card, (CONST_STRPTR)gm206ColdMessage(post));
            } else {
                unsigned legacy = card->directory.legacy_size;
                struct Gm206Firmware fw;
                BOOL own_preos = post == GM206_COLD_READY && readGm206Firmware(image, size, &fw) && fw.has_preos;
                unsigned keep = own_preos ? size : legacy;
                if (readGm206PerformanceLimits(image, size, &card->limits)) {
                    readGm206VoltageMap(image, size, &card->limits, &card->voltage_map);
                }
                if (!readGm206VoltageTable(image, size, &card->voltage)) {
                    card->voltage.mask = 0;
                }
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

static BOOL monitorBlock(struct Gm206Output* out, const struct Gm206Hdmi* port, unsigned block, UBYTE* data)
{
    if (port->native_dp) {
        return readGm206DpEdid(&out->display, port, block, data);
    }
    return readGm206HdmiEdid(&out->display, port, block, data);
}

static BOOL findMonitor(struct Gm206Card* card)
{
    struct ExecBase* SysBase = card->exec;
    struct Gm206Output* out = &card->output;
    struct Gm206Hdmi port;
    UBYTE base[128];

    for (unsigned i = 0; findGm206Port(out->rom, out->rom_size, i, &port); ++i) {
        unsigned heads = port.heads & card->heads;
        if (!heads || !monitorBlock(out, &port, 0, base)) {
            continue;
        }

        unsigned blocks = 1u + base[126];
        UBYTE* edid = AllocVec(128 * blocks, MEMF_PUBLIC);
        if (!edid) {
            return FALSE;
        }
        CopyMem(base, edid, 128);
        unsigned size = 128;
        for (unsigned block = 1; block < blocks; ++block) {
            if (!monitorBlock(out, &port, block, edid + size)) {
                break;
            }
            size += 128;
        }

        if (!bindGm206Hdmi(&out->display, &port, &out->binding)) {
            FreeVec(edid);
            if (out->binding.links) {
                return FALSE;
            }
            continue;
        }
        card->edid = edid;
        card->edid_size = size;
        out->port = port;
        out->head = __builtin_ctz(heads);
        out->audio = (struct Gm206Audio){0};
        if (!port.native_dp) {
            readGm206AudioEdid(edid, size, &out->audio);
        }
        unsigned route = port.connector + (port.native_dp ? 16 : 0);
        out->cold_init = card->cold_start && !(card->initialized_ports & (1u << route));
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

/* GTX programming fields follow the
 * individually MIT-licensed Nouveau nvkm/subdev/pci/gf100.c and gk104.c.
 * The root port is only read. Preserve all AER and lane error evidence. */
struct Gm206LinkEnd {
    struct pci_dev* dev;
    unsigned cap, aer, width, generation, speeds;
    ULONG corrected;
};

static BOOL describeEnd(struct Library* PCIEBase, struct pci_dev* dev, struct Gm206LinkEnd* end, BOOL upstream)
{
    if (!dev) {
        return FALSE;
    }

    unsigned cap = FindCapability(dev, 0x10);
    unsigned aer = FindExtCapability(dev, 1);
    if (cap < 0x40 || cap > 0xcc || (cap & 3) || aer < 0x100 || aer > 0xfe8 || (aer & 3)) {
        return FALSE;
    }

    unsigned flags = ReadExtConfigWord(cap + 2, dev);
    unsigned type = (flags >> 4) & 15;
    unsigned status = ReadExtConfigWord(cap + 18, dev);
    unsigned width = (status >> 4) & 63;
    unsigned generation = status & 15;
    if ((flags & 15) < 2 || (upstream ? (type != 4 && type != 6) : type > 1) ||
        !width || width > 32 || !generation || generation > 3 || (status & 0x800) ||
        (ReadExtConfigLong(aer, dev) & 65535) != 1) {
        return FALSE;
    }

    ULONG vector = ReadExtConfigLong(cap + 44, dev);
    unsigned maximum = ReadExtConfigLong(cap + 12, dev) & 15;
    unsigned target = ReadExtConfigWord(cap + 48, dev) & 15;
    unsigned speeds = gm206LinkSpeeds(vector, maximum, target);
    *end = (struct Gm206LinkEnd){dev, cap, aer, width, generation, speeds, ReadExtConfigLong(aer + 16, dev)};
    return speeds && end->corrected != ~0UL && !ReadExtConfigLong(aer + 4, dev);
}

static BOOL errorsStable(struct Library* PCIEBase, const struct Gm206LinkEnd* end)
{
    return !ReadExtConfigLong(end->aer + 4, end->dev) &&
        !(ReadExtConfigLong(end->aer + 16, end->dev) & ~end->corrected);
}

static BOOL linkAt(struct Library *PCIEBase, const struct Gm206LinkEnd *end, unsigned gen)
{
    return (ReadExtConfigWord(end->cap + 18, end->dev) & 0x0bff) == ((end->width << 4) | gen);
}

static BOOL audioQuiet(struct Library *PCIEBase, struct pci_dev *audio)
{
    unsigned cmd = pci_read_config_word(4, audio);
    unsigned cap = FindCapability(audio, 0x10);
    if (cmd == 0xffff || !cap || (ReadExtConfigWord(cap + 10, audio) & 0x20)) return FALSE;
    if (!(cmd & 4)) return TRUE;
    ULONG addr = 0, size = 0, flags = 0;
    struct TagItem tags[] = {{PRM_MemoryAddr0,(ULONG)&addr}, {PRM_MemorySize0,(ULONG)&size},
        {PRM_MemoryFlags0,(ULONG)&flags}, {TAG_DONE,0}};
    if (!(cmd & 2) || GetBoardAttrsA(audio, tags) != 3 || !addr || size < 0x400 || size - 1 > ~addr || (flags & 1)) return FALSE;

    UBYTE* regs = (UBYTE*)addr;
    unsigned gc = pci_inw(regs);
    unsigned count = ((gc >> 12) & 15) + ((gc >> 8) & 15) + ((gc >> 3) & 31);
    BOOL idle = gc != 0xffff && count && 0x80 + count * 32 <= size;
    for (unsigned i = 0; idle && i < count; ++i) {
        if (pci_inb(regs + 0x80 + i * 32) & 2) idle = FALSE;
    }
    return idle;
}

static BOOL requestLink(struct Gm206Card* card, const struct Gm206LinkEnd* root,
    const struct Gm206LinkEnd* gpu, unsigned gen)
{
    struct Library* PCIEBase = card->pci.library;
    if (pci_read_config_long(0, gpu->dev) != 0x140110de || (ReadExtConfigWord(gpu->cap + 10, gpu->dev) & 0x20)) {
        return FALSE;
    }

    ULONG old = card->output.display.registers.read32(&card->pci, 0x8c040);
    if (old == ~0UL) {
        return FALSE;
    }

    ULONG code = gm206LinkRequest(gen);
    if (!card->restore_generation) {
        card->restore_generation = gpu->generation;
    }
    writeNvidiaRegister(&card->pci, 0x8c040, (old & ~0xc0000UL) | code);
    ULONG now = card->output.display.registers.read32(&card->pci, 0x8c040);
    if (now == ~0UL || (now & 0xc0000UL) != code) {
        return FALSE;
    }
    writeNvidiaRegister(&card->pci, 0x8c040, now | 1);

    unsigned stable = 0;
    for (unsigned i = 0; i < 150; ++i) {
        delayNvidiaUs(&card->timer, 20000);
        if (!linkAt(PCIEBase, root, gen) || !linkAt(PCIEBase, gpu, gen)) {
            stable = 0;
            continue;
        }
        if (++stable == 5) {
            return TRUE;
        }

        // An idle link can train at Gen3 and start replaying packets as soon
        // as traffic begins. Exercise both directions with 64 KiB of read-only
        // BOOT0 transactions over the four intervals before enabling DMA.
        if (gen > card->restore_generation) {
            if (!errorsStable(PCIEBase, root) || !errorsStable(PCIEBase, gpu)) {
                card->link.errors |= 1u << gen;
                return FALSE;
            }
            for (unsigned j = 0; j < 4096; ++j) {
                ULONG boot = card->output.display.registers.read32(&card->pci, 0);
                if (((boot >> 20) & 0x1ff) != 0x126) {
                    return FALSE;
                }
            }
        }
    }
    return FALSE;
}

static BOOL setCardLink(struct Gm206Card* card, BOOL restore)
{
    /* Called only on acquisition before DMA or after release has stopped DMA.
     * Refuse to touch the link if another driver owns the sibling function. */
    struct Library* PCIEBase = card->pci.library;
    struct pci_dev* gpu = card->pci.board;
    struct pci_dev* parent = NULL;
    struct pci_dev* audio = NULL;
    struct pci_dev* dev = NULL;
    struct NvidiaLinkCheck release;
    struct NvidiaLinkCheck* link = restore ? &release : &card->link;
    ULONG bus = ~0UL, owner = 0;
    struct TagItem attrs[] = {{PRM_BusNumber, (ULONG)&bus}, {PRM_BoardOwner, (ULONG)&owner}, {TAG_DONE, 0}};

    link->reason = NV_LINK_OWNER;
    if (GetBoardAttrsA(gpu, attrs) != 2 || !bus || bus > 255 || owner != (ULONG)&card->pci.owner ||
        card->pci.register_size < 0x8c1c4 || (gpu->devfn & 7)) {
        return !restore;
    }

    link->reason = NV_LINK_TOPOLOGY;
    while ((dev = pci_find_device(0xffff, 0xffff, dev))) {
        if ((dev->devclass >> 8) == 0x0604 && pci_read_config_byte(0x19, dev) == bus) {
            if (parent) {
                return !restore;
            }
            parent = dev;
        }
        if (dev == gpu) {
            continue;
        }
        ULONG other_bus = ~0UL;
        struct TagItem other[] = {{PRM_BusNumber, (ULONG)&other_bus}, {TAG_DONE, 0}};
        if (GetBoardAttrsA(dev, other) != 1) {
            return !restore;
        }
        if (other_bus != bus) {
            continue;
        }
        if (dev->devfn != gpu->devfn + 1 || (dev->devclass >> 8) != 0x0403 || dev->vendor != 0x10de || audio) {
            return !restore;
        }
        audio = dev;
    }

    struct Gm206LinkEnd ep, root;
    if (!audio) {
        return !restore;
    }
    if (!describeEnd(PCIEBase, gpu, &ep, FALSE)) {
        link->reason = NV_LINK_GPU;
        return !restore;
    }
    link->initial = ep.generation;
    if (!describeEnd(PCIEBase, parent, &root, TRUE)) {
        link->reason = NV_LINK_BRIDGE;
        return !restore;
    }
    if (ep.width != root.width || ep.generation != root.generation) {
        link->reason = NV_LINK_DISAGREE;
        return !restore;
    }

    unsigned speeds = ep.speeds & root.speeds;
    unsigned gen = card->restore_generation;
    if (!restore) {
        ULONG cap = card->output.display.registers.read32(&card->pci, 0x8c1c0);
        ULONG features = card->output.display.registers.read32(&card->pci, 0x2241c);
        link->common = gm206FasterLink(speeds, 0, 3);
        link->limit = gm206LinkLimit(cap, features);
        gen = gm206FasterLink(speeds, ep.generation, link->limit);
        if (!gen) {
            link->reason = NV_LINK_LIMIT;
            return TRUE;
        }
    }

    if (!(speeds & (1u << gen)) || !(speeds & (1u << ep.generation))) {
        link->reason = NV_LINK_SPEEDS;
        return !restore;
    }

    struct TagItem claim[] = {{PRM_BoardOwner, (ULONG)&card->pci.owner}, {TAG_DONE, 0}};
    if (!SetBoardAttrsA(audio, claim)) {
        link->reason = NV_LINK_AUDIO_OWNED;
        return !restore;
    }

    BOOL ok = !restore;
    link->reason = NV_LINK_AUDIO_BUSY;
    if (audioQuiet(PCIEBase, audio)) {
        // A failed attempt can set sticky corrected-error bits. Keep that
        // evidence and compare the next candidate against its own baseline.
        while (!restore && gen) {
            link->attempted |= 1u << gen;
            BOOL trained = requestLink(card, &root, &ep, gen);
            if (trained && errorsStable(PCIEBase, &root) && errorsStable(PCIEBase, &ep)) {
                link->selected = gen;
                link->reason = NV_LINK_TRAINED;
                break;
            }
            if (!card->restore_generation) {
                link->reason = NV_LINK_REFUSED;
                break;
            }

            if (trained) {
                link->errors |= 1u << gen;
            }
            root.corrected = ReadExtConfigLong(root.aer + 16, root.dev);
            ep.corrected = ReadExtConfigLong(ep.aer + 16, ep.dev);
            gen = gm206FasterLink(speeds, ep.generation, gen - 1);
            if (root.corrected == ~0UL || ep.corrected == ~0UL ||
                ReadExtConfigLong(ep.aer + 4, ep.dev) || ReadExtConfigLong(root.aer + 4, root.dev)) {
                gen = 0;
            }
        }

        if (restore || (!gen && card->restore_generation)) {
            ok = requestLink(card, &root, &ep, card->restore_generation) &&
                !ReadExtConfigLong(ep.aer + 4, ep.dev) && !ReadExtConfigLong(root.aer + 4, root.dev);
            if (ok) {
                link->reason = NV_LINK_RESTORED;
                card->restore_generation = 0;
            }
        }
    }
    claim[0].ti_Data = 0;
    return SetBoardAttrsA(audio, claim) && ok;
}

static void reportProviderStage(struct Gm206Card* card, CONST_STRPTR stage)
{
    struct ExecBase* SysBase = card->exec;
    struct DosLibrary* DOSBase = (APTR)OpenLibrary("dos.library", 37);
    if (DOSBase) {
        SetVar((STRPTR)"NvidiaProviderTrial", stage, -1, GVF_GLOBAL_ONLY);
        CloseLibrary((APTR)DOSBase);
    }
}

static BOOL acquireCard(struct Gm206Card* card, const struct NvidiaAperture* framebuffer)
{
    struct ExecBase* SysBase = card->exec;
    struct Gm206Output* out = &card->output;
    out->display = (struct Gm206HdmiIo){nvidiaRegisterAccess(&card->pci), writeNvidiaRegister, &card->timer, delayNvidiaUs};
    out->firmware_io = (struct NvidiaPostIo){&card->pci, out->display.registers.read32, writeNvidiaRegister,
        readNvidiaByte, writeNvidiaByte, delayNvidiaUs, &card->timer};
    reportProviderStage(card, (CONST_STRPTR)"timer");
    card->timer.request.tr_node.io_Message.mn_Length = sizeof(card->timer.request);
    if (OpenDevice(TIMERNAME, UNIT_MICROHZ, &card->timer.request.tr_node, 0)) {
        card->timer.request.tr_node.io_Device = NULL;
        return FALSE;
    }

    struct Device* TimerBase = card->timer.request.tr_node.io_Device;
    struct EClockVal now;
    card->timer.frequency = ReadEClock(&now);
    struct NvidiaDisplay display;
    reportProviderStage(card, (CONST_STRPTR)"firmware");
    if (!card->timer.frequency || !readFirmware(card)) {
        return FALSE;
    }

    reportProviderStage(card, (CONST_STRPTR)"display-state");
    if (readGm206Display(&out->display.registers, &display) != NVIDIA_DISPLAY_OK) {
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
    reportProviderStage(card, (CONST_STRPTR)"link");
    if (!setCardLink(card, FALSE)) {
        return FALSE;
    }
    struct Gm206Vram vram;
    reportProviderStage(card, (CONST_STRPTR)"monitor");
    // Capabilities must be copied before opening the display channel. The
    // monitor and its transmitter may change while this channel is running.
    struct Gm206Hdmi port;
    for (unsigned i = 0; findGm206Port(out->rom, out->rom_size, i, &port); ++i) {
        card->heads |= port.heads & display.head_mask;
    }
    if (!card->heads || !display.sor_mask) {
        return FALSE;
    }
    for (unsigned i = 0; i < GM206_MAX_SORS; ++i) {
        unsigned head = (card->heads & (1u << i)) ? i : (unsigned)__builtin_ctz(card->heads);
        unsigned sor = (display.sor_mask & (1u << i)) ? i : (unsigned)__builtin_ctz(display.sor_mask);
        if (((card->heads | display.sor_mask) & (1u << i)) && !initGm206OutputCaps(&out->display, head, sor)) {
            return FALSE;
        }
    }

    card->hotplug_lines = gm206HotplugLines(out->rom, out->rom_size);
    card->cold_start = out->cold_init;
    out->head = __builtin_ctz(card->heads);
    if ((!findMonitor(card) && out->binding.links) || !buildClockTable(card)) {
        return FALSE;
    }

    reportProviderStage(card, (CONST_STRPTR)"BAR1");
    if (!useAperture(card, framebuffer)) {
        return FALSE;
    }

    reportProviderStage(card, (CONST_STRPTR)"VRAM");
    if (!readGm206Vram(&out->display.registers, &vram)) {
        return FALSE;
    }

    card->vram_mib = vram.total >> 20;
    struct NvidiaRegisters aperture = {card, card->bar1_size, readVram};
    card->memory = (struct Gm206Memory){aperture, writeVram};
    struct Gm206VramRange display_range;
    if (!findGm206VramRange(&out->display, vram.normal, aperture.size, &display_range)) {
        return FALSE;
    }
    card->initial_clocks = readGm206Clocks(&out->display.registers);
    InitSemaphore(&card->display_lock);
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
    reportProviderStage(card, (CONST_STRPTR)"display-channel");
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

static void releaseDeferredBindings(struct Gm206Card* card);
static void releaseRetainedObjects(struct Gm206Card* card);

static BOOL releaseCard(struct Gm206Card* card)
{
    struct Library* PCIEBase = card->pci.library;
    struct ExecBase* SysBase = card->exec;
    struct Library* RTG3DBase = card->registry;
    if (RTG3DBase) {
        if (RTG3DUnregisterProvider(&card->provider) != RTG3D_OK) {
            return FALSE;
        }
        card->registry = NULL;
        CloseLibrary(RTG3DBase);
    }
    if (card->async.count) {
        waitAsync(card, card->async.issued);
    }
    if (card->gr_context.bound ||
        (card->async.count && card->gr_queue.fifo && !abortGm206GrQueue(&card->gr_queue)) ||
        !closeGm206Queue(&card->gr_queue) || !stopUploadQueue(card)) {
        return FALSE;
    }
    while (card->async.count) {
        releaseAsyncHead(card);
    }
    card->async.p96_pending = FALSE;
    releaseUploadOrphan(card);
    if (card->ce.queue.fifo && !closeGm206Ce(&card->ce)) {
        return FALSE;
    }
    releaseDeferredBindings(card);
    if (card->async.failed || card->async.lost) {
        releaseRetainedObjects(card);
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
    if (card->output.audio.enabled &&
        !disableGm206Audio(&card->output.display, card->output.head, card->output.binding.sor, &card->output.audio)) {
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
        ReleaseDMAMemoryForBoard(card->pci.board, card->async.allocation, ASYNC_SLOTS * card->async.slot_bytes + 4095);
        card->async.allocation = NULL;
        card->async.data = NULL;
        card->async.slot_bytes = 0;
    }
    if (card->output.binding.links && !unbindGm206Hdmi(&card->output.display, &card->output.binding)) {
        return FALSE;
    }
    card->bar1 = NULL;
    if (card->restore_generation && !setCardLink(card, TRUE)) {
        return FALSE;
    }
    if (card->timer.request.tr_node.io_Device) {
        CloseDevice(&card->timer.request.tr_node);
        card->timer.request.tr_node.io_Device = NULL;
    }
    FreeVec(card->clocks);
    FreeVec(card->edid);
    FreeVec(card->bios);
    trimShaderCache(SysBase, &card->shaders, 0);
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

BOOL findGm206Card(struct List* boards, struct BoardInfo* board, struct ExecBase* SysBase, struct Library* PCIEBase)
{
    struct pci_dev* device = NULL;

    while ((device = pci_find_device(0x10de, 0x1401, device))) {
        struct Gm206Card* card = AllocVec(sizeof(*card), MEMF_PUBLIC | MEMF_CLEAR);
        if (!card) {
            break;
        }
        card->exec = SysBase;
        InitSemaphore(&card->shaders.lock);
        card->shaders.entries.lh_Head = (APTR)&card->shaders.entries.lh_Tail;
        card->shaders.entries.lh_TailPred = (APTR)&card->shaders.entries.lh_Head;
        card->shaders.limit = AvailMem(MEMF_FAST) / 32;
        if (card->shaders.limit > 8 * 1024 * 1024) {
            card->shaders.limit = 8 * 1024 * 1024;
        }
        // The display channel and P96 both need BAR1. Check the PCI catalog
        // before enabling memory decoding or starting the GPU firmware.
        struct NvidiaAperture framebuffer;
        if (!getNvidiaAperture(PCIEBase, device, &framebuffer)) {
            reportProviderStage(card, (CONST_STRPTR)"BAR1 unavailable");
            FreeVec(card);
            continue;
        }

        reportProviderStage(card, (CONST_STRPTR)"claim");
        if (claimNvidiaRegisters(PCIEBase, device, &card->pci, TRUE) == NVIDIA_PCI_OK &&
            acquireCard(card, &framebuffer)) {
            reportProviderStage(card, (CONST_STRPTR)"display-ready");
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

static unsigned displayBytes(RGBFTYPE format)
{
    switch (format) {
        case RGBFB_CLUT:
            return 1;
        case RGBFB_R5G6B5PC:
            return 2;
        case RGBFB_B8G8R8A8:
            return 4;
        default:
            return 0;
    }
}

static LONG resolveClock(struct BoardInfo* board asm("a0"), struct ModeInfo* mode asm("a1"), ULONG hz asm("d0"),
    RGBFTYPE format asm("d7"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    if (!mode || !hz || !displayBytes(format)) {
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
    return index < card->clock_count && displayBytes(format)
        ? card->clocks[index].hz : 0;
}

static BOOL updateDisplay(struct Gm206Card* card)
{
    struct Gm206Output* out = &card->output;
    if (!card->selected || !card->mode.width || !card->surface.width || !card->edid) {
        return TRUE;
    }

    BOOL ok = setGm206Output(out, &card->mode, &card->surface, card->viewport, card->visible);
    if (!out->cold_init) {
        unsigned route = out->port.connector + (out->port.native_dp ? 16 : 0);
        card->initialized_ports |= 1u << route;
    }
    return ok;
}

static void setGeometry(struct BoardInfo* board asm("a0"), struct ModeInfo* mode asm("a1"), BOOL border asm("d0"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    if (!mode || !mode->Width || !mode->Height || !mode->PixelClock ||
        (mode->Depth != 8 && mode->Depth != 16 && mode->Depth != 32) ||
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
    struct ExecBase* SysBase = card->exec;
    ObtainSemaphore(&card->display_lock);
    if (card->viewport.width != mode->Width || card->viewport.height != mode->Height || board->Depth != mode->Depth) {
        card->surface.width = 0;
    }
    card->mode = timing;
    board->ModeInfo = mode;
    board->Depth = mode->Depth;
    board->Border = border;
    updateDisplay(card);
    ReleaseSemaphore(&card->display_lock);
}

static void setPanning(struct BoardInfo* board asm("a0"), UBYTE* memory asm("a1"), UWORD width asm("d0"),
    UWORD height asm("d3"), WORD x asm("d1"), WORD y asm("d2"), RGBFTYPE format asm("d7"))
{
    (void)height; // Not supplied by older rtg.library versions.
    waitBlitter(board);
    struct Gm206Card* card = (APTR)board->CardData[0];
    struct ModeInfo* mode = board->ModeInfo;
    unsigned bytes = displayBytes(format);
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

    struct ExecBase* SysBase = card->exec;
    ObtainSemaphore(&card->display_lock);
    if (bytes == 1 && !card->output.palette_offset &&
        !setGm206Palette(&card->output, (const UBYTE*)board->CLUT)) {
        ReleaseSemaphore(&card->display_lock);
        return;
    }
    card->surface = (struct Gm206Surface){.address = card->channel.pixels - card->channel.dma_base + offset,
        .bytes = board->MemorySize - offset, .width = width, .height = rows, .pitch = pitch,
        .format = bytes == 1 ? GM206_I8 : bytes == 2 ? GM206_R5G6B5 : GM206_A8R8G8B8};
    card->viewport = (struct Gm206Rect){.x = x, .y = y, .width = mode->Width, .height = mode->Height};
    if (updateDisplay(card)) {
        board->XOffset = x;
        board->YOffset = y;
    }
    ReleaseSemaphore(&card->display_lock);
}

static void setColors(struct BoardInfo* board asm("a0"), UWORD first asm("d0"), UWORD count asm("d1"))
{
    if (!count || first >= 256 || count > 256 - first) {
        return;
    }

    struct Gm206Card* card = (APTR)board->CardData[0];
    // Picasso96 can call once per pen, even for one LoadRGB32. Let the
    // display process latch a complete palette without blocking the caller.
    if (!card->palette_pending) {
        struct ExecBase* SysBase = card->exec;
        card->palette_pending = TRUE;
        Signal(card->monitor, SIGBREAKF_CTRL_E);
    }
}

static BOOL setDisplay(struct BoardInfo* board asm("a0"), BOOL enabled asm("d0"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    struct ExecBase* SysBase = card->exec;
    ObtainSemaphore(&card->display_lock);
    BOOL ok = !card->edid || !card->selected || !card->mode.width || !card->surface.width ||
        displayGm206Output(&card->output, !!enabled);
    if (ok) {
        card->visible = !!enabled;
    }
    ReleaseSemaphore(&card->display_lock);
    return ok;
}

static BOOL setSwitch(struct BoardInfo* board asm("a0"), BOOL enabled asm("d0"))
{
    struct Gm206Card* card = (APTR)board->CardData[0];
    struct ExecBase* SysBase = card->exec;
    ObtainSemaphore(&card->display_lock);
    BOOL previous = board->MoniSwitch;
    if (card->selected != !!enabled) {
        card->selected = !!enabled;
        if (card->edid && !(enabled ? updateDisplay(card) : blankGm206Output(&card->output))) {
            card->selected = !enabled;
            ReleaseSemaphore(&card->display_lock);
            return previous;
        }
    }
    board->MoniSwitch = !!enabled;
    ReleaseSemaphore(&card->display_lock);
    return previous;
}

static BOOL syncState(struct BoardInfo* board asm("a0"), BOOL expected asm("d0"))
{
    (void)expected;
    struct Gm206Card* card = (APTR)board->CardData[0];
    const struct NvidiaRegisters* io = &card->output.display.registers;
    unsigned h = card->output.head;
    if (!card->output.attached || !card->selected || !card->mode.height) {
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
    if (!card->output.attached || !card->selected || !card->mode.height) {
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

static BOOL pixelSurface(struct Gm206Card* card, const struct RenderInfo* ri, RGBFTYPE format,
    WORD y, WORD height, struct Gm206Surface* surface)
{
    unsigned cpp = displayBytes(format);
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
        .format = cpp == 1 ? GM206_I8 : cpp == 2 ? GM206_R5G6B5 : GM206_A8R8G8B8,
    };
    return TRUE;
}

// Indexed pixels are byte transfers for the copy engine. Do not bind
// them as direct-colour 902D or 3D surfaces.
static BOOL drawingSurface(struct Gm206Card* card, const struct RenderInfo* ri, RGBFTYPE format,
    WORD y, WORD height, struct Gm206Surface* surface)
{
    return format != RGBFB_CLUT && pixelSurface(card, ri, format, y, height, surface);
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
        if (batch) {
            // Reserve a draw-ready and copy-ready semaphore for every
            // outstanding slot, beyond the existing completion semaphores.
            uint64_t stride = ASYNC_SLOTS * 16;
            struct Gm206Queue *graphics = &card->gr_queue;
            uint32_t offset = batch->push.fence - graphics->fence_va;
            if (command->operation != NVIDIA_RENDER_STORE || !offset || offset > stride)
                return FALSE;

            uint64_t drawn = batch->push.fence + stride;
            uint64_t copied = drawn + stride;
            batch->push.used = encodeGm206QueuedStore(&linear, &tiled, drawn, copied,
                batch->push.fence, batch->push.sequence, batch->push.words, batch->push.capacity);
            if (!batch->push.used)
                return FALSE;

            writeVram(card, graphics->fence + offset + stride, 0);
            writeVram(card, graphics->fence + offset + 2 * stride, 0);
            return TRUE;
        }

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
    if (mask == 255 && x >= 0 && width > 0 && pixelSurface(card, ri, format, y, height, &dst)) {
        struct ExecBase* SysBase = card->exec;
        const struct Gm206Rect rect = {x, y, width, height};

        ObtainSemaphore(&card->engine_lock);
        // Keep dependent P96 drawing on its existing queue until it drains.
        // An independent fill can still use the copy engine.
        if (format != RGBFB_CLUT && card->async.p96_pending && card->gr_ready && card->invert_ready) {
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
    if (filled) {
        ++card->blits.fills;
    } else {
        ++card->blits.fillDefaults;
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
    if (sx < 0 || dx < 0 || width <= 0 || !pixelSurface(card, source, format, sy, height, &src) ||
        !pixelSurface(card, destination, format, dy, height, &dst)) {
        return FALSE;
    }

    struct ExecBase* SysBase = card->exec;
    const struct Gm206Rect rect = {.x = sx, .y = sy, .width = width, .height = height};
    enum Gm206Submit result = GM206_NOT_SUBMITTED;

    ObtainSemaphore(&card->engine_lock);
    if (format != RGBFB_CLUT && card->async.p96_pending && card->gr_ready && card->overlap_ready) {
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
        ULONG transfer_bytes = (ULONG)width * height * displayBytes(format);
        if (format != RGBFB_CLUT && card->gr_ready && card->overlap_ready && transfer_bytes >= 64 * 1024) {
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
    struct Gm206Card* card = (APTR)board->CardData[0];
    if (mask == 255 && copyPixels(card, ri, ri, sx, sy, dx, dy, width, height, format)) {
        ++card->blits.copies;
    } else {
        ++card->blits.copyDefaults;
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
    if (src && src->Memory && (ULONG)src->Memory - (ULONG)board->MemoryBase >= board->MemorySize) {
        ++card->blits.externalSources;
    }
    if (copied) {
        ++card->blits.copies;
    } else {
        ++card->blits.copyDefaults;
        waitBlitter(board);
        board->BlitRectNoMaskCompleteDefault(board, src, dst, sx, sy, dx, dy, width, height, op, format);
    }
}

// GPIO input sense follows Nouveau nvkm/subdev/gpio/gf119.c at
// fe6ff8d5d675c017 (MIT, Copyright 2012 Red Hat Inc., see COPYING.MIT).
static unsigned hotplugState(struct Gm206Card* card)
{
    struct NvidiaRegisters* io = &card->output.display.registers;
    unsigned state = 0;
    for (unsigned lines = card->hotplug_lines; lines; lines &= lines - 1) {
        unsigned pin = __builtin_ctz(lines);
        if (io->read32(io->context, 0xd610 + 4 * pin) & 0x4000) {
            state |= 1u << pin;
        }
    }
    return state;
}

static BOOL sameMonitor(struct Gm206Card* card)
{
    UBYTE base[128];
    struct Gm206Output* out = &card->output;
    if (!monitorBlock(out, &out->port, 0, base)) {
        return FALSE;
    }
    for (unsigned i = 0; i < sizeof(base); ++i) {
        if (base[i] != card->edid[i]) {
            return FALSE;
        }
    }
    // A monitor can return on the same socket before the poll interval
    // expires. Retrain it if it lost synchronization while disconnected.
    if (out->attached && out->port.native_dp) {
        uint8_t status[3];
        if (!gm206Aux(&out->display, out->port.aux, 9, 0x202, status, 3) || !(status[2] & 1)) {
            return FALSE;
        }
        for (unsigned lane = 0; lane < out->armed.dp.lanes; ++lane) {
            if (((status[lane / 2] >> (4 * (lane & 1))) & 7) != 7) {
                return FALSE;
            }
        }
    }
    return TRUE;
}

static void presentPalette(struct Gm206Card* card)
{
    struct ExecBase* SysBase = card->exec;
    UBYTE rgb[256 * 3];

    ObtainSemaphore(&card->display_lock);
    // Allow new requests during the hardware update. Neither the source
    // CLUT nor the active GPU table may be used as the staging buffer.
    Disable();
    card->palette_pending = FALSE;
    CopyMem(card->board->CLUT, rgb, sizeof(rgb));
    Enable();

    setGm206Palette(&card->output, rgb);
    ReleaseSemaphore(&card->display_lock);
}

// Use the board's open microsecond timer with a private reply port. Keep
// the hotplug deadline independent of the number of palette changes.
static void waitMonitor(struct Gm206Card* card, struct timerequest* timer)
{
    struct ExecBase* SysBase = card->exec;
    struct IORequest* io = &timer->tr_node;
    struct MsgPort* port = io->io_Message.mn_ReplyPort;
    if (!port) {
        struct DosLibrary* DOSBase = card->monitor_dos;
        for (unsigned i = 0; i < 10; ++i) {
            if (card->palette_pending) {
                presentPalette(card);
            }
            Delay(1);
        }
        return;
    }

    io->io_Command = TR_ADDREQUEST;
    timer->tr_time.tv_secs = 0;
    timer->tr_time.tv_micro = 200000;
    SendIO(io);
    while (!CheckIO(io)) {
        if (card->palette_pending) {
            presentPalette(card);
        } else {
            Wait((1UL << port->mp_SigBit) | SIGBREAKF_CTRL_E);
        }
    }
    WaitIO(io);
}

// This process lives with the initialized board. Picasso96 retains its
// callbacks, so releaseGm206Cards refuses to expunge initialized instances.
static void monitorProcess(void)
{
    struct ExecBase* SysBase = *(struct ExecBase**)4;
    struct Process* self = (APTR)FindTask(NULL);
    WaitPort(&self->pr_MsgPort);
    struct Message* start = GetMsg(&self->pr_MsgPort);
    struct Gm206Card* card = (APTR)((UBYTE*)start - offsetof(struct Gm206Card, monitor_start));
    struct Gm206Output* out = &card->output;
    unsigned state = hotplugState(card);
    unsigned ticks = 1;
    BOOL missed = FALSE;

    struct timerequest timer = card->timer.request;
    timer.tr_node.io_Message.mn_ReplyPort = CreateMsgPort();

    for (;;) {
        waitMonitor(card, &timer);
        unsigned now = hotplugState(card);
        if (now == state && --ticks) {
            continue;
        }
        state = now;
        ticks = card->edid && card->hotplug_lines ? 50 : 5;
        if (!AttemptSemaphore(&card->display_lock)) {
            ticks = 1;
            continue;
        }

        if (card->edid && !sameMonitor(card)) {
            // Debounce transient EDID failures before losing a working route.
            if (!missed || !blankGm206Output(out) || !unbindGm206Hdmi(&out->display, &out->binding)) {
                missed = TRUE;
                ticks = 1;
                ReleaseSemaphore(&card->display_lock);
                continue;
            }

            FreeVec(card->edid);
            card->edid = NULL;
            card->edid_size = 0;
            publishEdid(card);
        }
        missed = FALSE;
        if (!card->edid) {
            if (findMonitor(card)) {
                publishEdid(card);
            } else {
                ticks = 5;
            }
        }
        if (card->edid && !out->attached && !card->channel.failed) {
            updateDisplay(card);
        }
        ReleaseSemaphore(&card->display_lock);
    }
}

static BOOL startMonitor(struct Gm206Card* card)
{
    struct ExecBase* SysBase = card->exec;
    struct DosLibrary* DOSBase = (APTR)OpenLibrary("dos.library", 37);
    if (!DOSBase) {
        return FALSE;
    }

    struct Process* task = CreateNewProcTags(NP_Entry, (ULONG)monitorProcess, NP_Name, (ULONG)"GTX 960 display",
        NP_StackSize, 16384, NP_Priority, 0, NP_CopyVars, FALSE, NP_Input, 0, NP_Output, 0,
        NP_CloseInput, FALSE, NP_CloseOutput, FALSE, TAG_DONE);
    if (!task) {
        CloseLibrary((APTR)DOSBase);
        return FALSE;
    }

    card->monitor = &task->pr_Task;
    card->monitor_dos = DOSBase;
    card->monitor_start.mn_Length = sizeof(card->monitor_start);
    PutMsg(&task->pr_MsgPort, &card->monitor_start);
    return TRUE;
}

static CONST_STRPTR registerGm206Provider(struct Gm206Card* card);

BOOL initGm206Card(struct Gm206Card* card)
{
    struct BoardInfo* board = card->board;
    struct ExecBase* SysBase = card->exec;
    ObtainSemaphore(&card->display_lock);
    if (!startMonitor(card)) {
        ReleaseSemaphore(&card->display_lock);
        return FALSE;
    }
    openEngines(card);
    board->CardData[0] = (ULONG)card;
    card->allocate = board->AllocCardMem;
    if (card->allocate) {
        board->AllocCardMem = allocate;
    }
    struct Library* rtg = OpenLibrary("rtg.library", 42);
    if (rtg) {
        card->allocate_abs = board->AllocCardMemAbs;
        if (card->allocate_abs) {
            board->AllocCardMemAbs = allocateAbsolute;
        }
        CloseLibrary(rtg);
    }
    board->SetColorArray = setColors;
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
    ReleaseSemaphore(&card->display_lock);
    reportProviderStage(card, (CONST_STRPTR)"register");
    reportProviderStage(card, registerGm206Provider(card));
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

static unsigned nativeProgramBucket(const struct NvidiaProgramHandle* program)
{
    return ((uintptr_t)program >> 4) & (PROGRAM_BUCKETS - 1);
}

static struct NvidiaProgramHandle** nativeProgramSlot(struct Gm206Card* card, const struct NvidiaProgramHandle* program)
{
    struct NvidiaProgramHandle** slot = &card->programs[nativeProgramBucket(program)];
    while (*slot && *slot != program) {
        slot = &(*slot)->next;
    }
    return slot;
}

static struct NvidiaProgramHandle* createProgramOnCard(struct Gm206Card* card, const void* data, ULONG bytes)
{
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
                if (slot[stage] != UINT32_MAX && symbol.type == 0x8b60) { // GL_SAMPLER_CUBE
                    program->cube_slots[stage] |= ((1UL << symbol.array_size) - 1) << slot[stage];
                }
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
    struct NvidiaProgramHandle** bucket = &card->programs[nativeProgramBucket(program)];
    program->next = *bucket;
    *bucket = program;
    ReleaseSemaphore(&card->engine_lock);
    return program;
}

struct NvidiaProgramHandle* createGm206Program(struct List* boards, const struct RenderInfo* surface,
    const void* data, ULONG bytes)
{
    return createProgramOnCard(renderingCard(boards, surface), data, bytes);
}

static BOOL deleteProgramOnCard(struct Gm206Card* card, struct NvidiaProgramHandle* program)
{
    struct ExecBase* SysBase = card->exec;

    lockSynchronous(card);
    struct NvidiaProgramHandle** entry = nativeProgramSlot(card, program);
    BOOL found = *entry != NULL && !card->async.count;
    if (found) {
        *entry = program->next;
    }
    ReleaseSemaphore(&card->engine_lock);

    if (found) {
        card->board->FreeCardMem(card->board, program->storage);
        FreeVec(program);
    }
    return found;
}

void deleteGm206Program(struct List* boards, struct NvidiaProgramHandle* program)
{
    for (struct Node* node = boards->lh_Head; program && node->ln_Succ; node = node->ln_Succ) {
        if (deleteProgramOnCard((APTR)node, program)) {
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

static struct NvidiaVertexStream* createVertexStreamOnCard(struct Gm206Card* card,
    const FLOAT* attributes, ULONG rows)
{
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

    ObtainSemaphore(&card->engine_lock);
    struct NvidiaVertexStream** bucket = &card->vertex_streams[((ULONG)stream >> 4) & 63];
    stream->next = *bucket;
    *bucket = stream;
    ReleaseSemaphore(&card->engine_lock);
    return stream;
}

struct NvidiaVertexStream* createGm206VertexStream(struct List* boards, const struct RenderInfo* surface,
    const FLOAT* attributes, ULONG rows)
{
    return createVertexStreamOnCard(renderingCard(boards, surface), attributes, rows);
}

static struct NvidiaVertexStream* unlinkVertexStream(struct Gm206Card* card, struct NvidiaVertexStream* stream)
{
    struct NvidiaVertexStream** slot = vertexStreamSlot(card, stream);
    stream = *slot;
    if (stream) {
        *slot = stream->next;
    }
    return stream;
}

void deleteGm206VertexStream(struct List* boards, const struct NvidiaVertexStream* handle)
{
    for (struct Node* node = boards->lh_Head; handle && node->ln_Succ; node = node->ln_Succ) {
        struct Gm206Card* card = (APTR)node;
        struct ExecBase* SysBase = card->exec;
        lockSynchronous(card);
        struct NvidiaVertexStream* stream = card->async.count ? NULL :
            unlinkVertexStream(card, (struct NvidiaVertexStream*)handle);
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

static struct Gm206MipImage* createAlignedMipImage(struct Gm206Card* card, unsigned format, UWORD width, UWORD height,
    UWORD levels, ULONG alignment, unsigned faces)
{
    if (!card || !card->gr_ready || !card->ce_ready) {
        return NULL;
    }

    const ULONG paddingLimit = alignment - 1;
    struct BoardInfo* board = card->board;
    struct Gm206MipLayout layout;
    if (!layoutGm206MipChain(format, width, height, levels, &layout) ||
        (uint64_t)layout.bytes * faces + paddingLimit > board->MemorySize || !board->AllocCardMem || !board->FreeCardMem) {
        return NULL;
    }

    struct ExecBase* SysBase = card->exec;
    struct Gm206MipImage* image = AllocVec(sizeof(*image), MEMF_PUBLIC | MEMF_CLEAR);
    if (!image) {
        return NULL;
    }
    image->faces = faces;
    ULONG allocation = layout.bytes * faces + paddingLimit;
    image->storage = board->AllocCardMem(board, allocation, FALSE, FALSE, 0, NULL, RGBFB_NONE);
    if (!image->storage) {
        FreeVec(image);
        return NULL;
    }
    ULONG offset = (ULONG)image->storage - (ULONG)board->MemoryBase;
    if (offset > board->MemorySize - allocation) {
        board->FreeCardMem(board, image->storage);
        FreeVec(image);
        return NULL;
    }

    uint64_t address = card->channel.pixels + offset;
    unsigned padding = (alignment - (address & paddingLimit)) & paddingLimit;
    image->address = address + padding;
    image->view.rgba = (UBYTE*)image->storage + padding;
    image->view.pitch = layout.levels[0].pitch;
    image->layout = layout;
    return image;
}

static struct Gm206MipImage* createMipImageOnCard(struct Gm206Card* card, UWORD width, UWORD height, UWORD levels)
{
    struct Gm206MipImage* image = createAlignedMipImage(card, GM206_RGBA8, width, height, levels, 512, 1);
    if (!image) {
        return NULL;
    }

    // Only the public mip API looks images up by view. RTG3D owns its images
    // through binding-local handles and passes them directly to the sampler.
    struct ExecBase* SysBase = card->exec;
    ObtainSemaphore(&card->engine_lock);
    image->next = card->mip_images;
    card->mip_images = image;
    ReleaseSemaphore(&card->engine_lock);
    return image;
}

static void freeMipImage(struct Gm206Card* card, struct Gm206MipImage* image)
{
    struct ExecBase* SysBase = card->exec;
    card->board->FreeCardMem(card->board, image->storage);
    FreeVec(image);
}

const struct NvidiaMipImage* createGm206MipImage(struct List* boards, struct BoardInfo* board,
    UWORD width, UWORD height, UWORD levels)
{
    struct Gm206MipImage* image = createMipImageOnCard(findGm206Board(boards, board), width, height, levels);
    return image ? &image->view : NULL;
}

static uint64_t mipAddress(const struct Gm206MipImage* image)
{
    return image->address + (image->layout.format == GM206_DEPTH16 ? GM206_Z16_VA : GM206_COLOR_VA);
}

static BOOL uploadMipLevel(struct Gm206Card* card, struct Gm206MipImage* image, unsigned face, unsigned level,
    const void* rgba, ULONG pitch)
{
    if (!rgba || face >= image->faces || level >= image->layout.count || !card->ce_ready) {
        return FALSE;
    }

    const struct Gm206MipLevel* mip = &image->layout.levels[level];
    ULONG offset = (ULONG)rgba - (ULONG)card->board->MemoryBase;
    uint64_t source_bytes = (uint64_t)pitch * mip->rows;
    if (offset >= card->board->MemorySize || source_bytes > card->board->MemorySize - offset) {
        return FALSE;
    }

    // Color and compressed blocks are copied as words. Depth uses 16-bit elements.
    BOOL depth = image->layout.format == GM206_DEPTH16;
    enum Gm206PixelFormat format = depth ? GM206_Z16_UNORM : GM206_A8R8G8B8;
    unsigned width = depth ? mip->width : mip->row_bytes / 4;
    struct Gm206Surface source = {card->channel.pixels + offset, source_bytes, pitch,
        width, mip->rows, format};
    if (source.address < image->address + image->layout.bytes * image->faces && image->address < source.address + source.bytes) {
        return FALSE;
    }

    uint64_t bytes = ((mip->rows + 7u) & ~7u) * mip->pitch;
    struct Gm206Surface destination = {mipAddress(image) + face * image->layout.bytes + mip->offset, bytes, mip->pitch,
        width, mip->rows, format};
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
    image->uploaded[face] |= 1u << level;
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
                BOOL ok = !card->async.count && uploadMipLevel(card, image, 0, level, rgba, pitch);
                ReleaseSemaphore(&card->engine_lock);
                return ok;
            }
        }
        ReleaseSemaphore(&card->engine_lock);
    }
    return FALSE;
}

static BOOL deleteMipImageOnCard(struct Gm206Card* card, const struct NvidiaMipImage* view)
{
    struct ExecBase* SysBase = card->exec;

    lockSynchronous(card);
    struct Gm206MipImage** slot = &card->mip_images;
    while (*slot && &(*slot)->view != view) {
        slot = &(*slot)->next;
    }
    struct Gm206MipImage* image = card->async.count ? NULL : *slot;
    if (image) {
        *slot = image->next;
        card->valid_samplers = 0;
    }
    ReleaseSemaphore(&card->engine_lock);

    if (image) {
        freeMipImage(card, image);
    }
    return image != NULL;
}

void deleteGm206MipImage(struct List* boards, const struct NvidiaMipImage* view)
{
    for (struct Node* node = boards->lh_Head; view && node->ln_Succ; node = node->ln_Succ) {
        if (deleteMipImageOnCard((APTR)node, view)) {
            return;
        }
    }
}

static void releaseRetainedObjects(struct Gm206Card* card)
{
    struct ExecBase* SysBase = card->exec;
    while (card->mip_images) {
        deleteMipImageOnCard(card, &card->mip_images->view);
    }

    for (unsigned i = 0; i < PROGRAM_BUCKETS; ++i) {
        while (card->programs[i]) {
            deleteProgramOnCard(card, card->programs[i]);
        }
    }

    for (unsigned i = 0; i < 64; ++i) {
        while (card->vertex_streams[i]) {
            struct NvidiaVertexStream* stream = card->vertex_streams[i];
            card->vertex_streams[i] = stream->next;
            card->board->FreeCardMem(card->board, stream->storage);
            FreeVec(stream);
        }
    }
}

/* Linked TIC/TSC indices are local to the descriptor pool, while the
 * compiler addresses a separate CB1 handle table in each shader stage. */
static BOOL describeSamplerImage(struct Gm206Card* card, const struct NvidiaSampler2D* view,
    const struct Gm206MipImage* image, BOOL written, struct Gm206TextureDescriptor* descriptor)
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
    if (mip_filter && !image) {
        image = card->mip_images;
        while (image && image->view.rgba != view->rgba) {
            image = image->next;
        }
        if (!image) {
            return FALSE;
        }
    }
    if (image) {
        unsigned levels = mip_filter ? image->layout.count : 1;
        unsigned mask = (1u << levels) - 1;
        if (image->view.rgba != view->rgba || image->layout.levels[0].width != view->width ||
            image->layout.levels[0].height != view->height || image->view.pitch != view->pitch) {
            return FALSE;
        }
        for (unsigned face = 0; face < image->faces; ++face) {
            if (((image->uploaded[face] | (written ? 1UL : 0)) & mask) != mask) {
                return FALSE;
            }
        }

        texture.address = mipAddress(image);
        texture.bytes = image->layout.bytes * image->faces;
        if (image->faces == 6) {
            return describeGm206CubeMap(image->layout.format, &texture, image->layout.count, mip_filter,
                view->min_filter >= 0x2702, descriptor);
        }
        if (!describeGm206MipChain(image->layout.format, &texture, levels,
                mip_filter && view->min_filter >= 0x2702, descriptor)) {
            return FALSE;
        }
        if (image->depthRedOnly) {
            // Select constant zero for green and blue in the texture header.
            descriptor->image[0] &= ~((7u << 22) | (7u << 25));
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

static BOOL describeSampler(struct Gm206Card* card, const struct NvidiaSampler2D* view,
    struct Gm206TextureDescriptor* descriptor)
{
    return describeSamplerImage(card, view, NULL, FALSE, descriptor);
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
    struct NvidiaProgramHandle* program = *nativeProgramSlot(card, draw->program);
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
        size = image->layout.bytes * image->faces;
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
            const struct Gm206MipImage* image = batch->mip_images ? batch->mip_images[s][i] : NULL;
            // The shared provider allocates the drawable and images separately.
            // Legacy callers may supply views within the render target itself.
            BOOL written = (batch->pendingImageWrites & (1UL << index)) != 0;
            if (!describeSamplerImage(card, view, image, written, &d) ||
                (!image && samplesTarget(card, view, batch->member->draw->state))) {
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

// A vertex can begin at any byte offset. Use word loads only when
// both the first component and the row stride preserve alignment.
typedef ULONG VertexWord __attribute__((may_alias, aligned(2)));

static inline __attribute__((always_inline)) void copyVertexWords(ULONG* dst, const UBYTE* src,
    ULONG rows, ULONG stride, unsigned width)
{
    for (ULONG row = 0; row < rows; ++row, dst += width) {
        const VertexWord* in = (const VertexWord*)(src + row * stride);
        dst[0] = __builtin_bswap32(in[0]);
        if (width >= 2) {
            dst[1] = __builtin_bswap32(in[1]);
        }
        if (width >= 3) {
            dst[2] = __builtin_bswap32(in[2]);
        }
        if (width >= 4) {
            dst[3] = __builtin_bswap32(in[3]);
        }
    }
}

static inline __attribute__((always_inline)) ULONG readVertexWord(const UBYTE* source)
{
    ULONG value;
    __builtin_memcpy(&value, source, sizeof(value));
    return __builtin_bswap32(value);
}

static inline __attribute__((always_inline)) UWORD readVertexHalf(const UBYTE* source)
{
    UWORD value;
    __builtin_memcpy(&value, source, sizeof(value));
    return __builtin_bswap16(value);
}

static void copyVertexRows(ULONG* dst, const UBYTE* src, ULONG rows, ULONG stride,
    unsigned cpp, unsigned width, unsigned supplied, ULONG one)
{
    if (width == supplied && !(((uintptr_t)src | stride) & 1)) {
        if (cpp == 4) {
            switch (width) {
                case 1:
                    copyVertexWords(dst, src, rows, stride, 1);
                    return;
                case 2:
                    copyVertexWords(dst, src, rows, stride, 2);
                    return;
                case 3:
                    copyVertexWords(dst, src, rows, stride, 3);
                    return;
                case 4:
                    copyVertexWords(dst, src, rows, stride, 4);
                    return;
            }
        }

        if (cpp == 1 && width == 4) {
            // Four byte components retain their order on the GPU.
            for (ULONG row = 0; row < rows; ++row) {
                dst[row] = *(const VertexWord*)(src + row * stride);
            }
            return;
        }
    }

    if (cpp == 4 && width == 2 && supplied == 2) {
        for (ULONG row = 0; row < rows; ++row, dst += 2) {
            const UBYTE* in = src + row * stride;
            dst[0] = readVertexWord(in);
            dst[1] = readVertexWord(in + 4);
        }
        return;
    }

    if (cpp == 4 && width == 3 && supplied == 3) {
        for (ULONG row = 0; row < rows; ++row, dst += 3) {
            const UBYTE* in = src + row * stride;
            dst[0] = readVertexWord(in);
            dst[1] = readVertexWord(in + 4);
            dst[2] = readVertexWord(in + 8);
        }
        return;
    }

    if (cpp == 4 && width == 4 && supplied == 2) {
        ULONG last = __builtin_bswap32(one);
        for (ULONG row = 0; row < rows; ++row, dst += 4) {
            const UBYTE* in = src + row * stride;
            dst[0] = readVertexWord(in);
            dst[1] = readVertexWord(in + 4);
            dst[2] = 0;
            dst[3] = last;
        }
        return;
    }

    if (cpp == 2 && width == 3 && supplied == 3) {
        UWORD* out = (UWORD*)dst;
        for (ULONG row = 0; row < rows; ++row, out += 3) {
            const UBYTE* in = src + row * stride;
            out[0] = readVertexHalf(in);
            out[1] = readVertexHalf(in + 2);
            out[2] = readVertexHalf(in + 4);
        }
        return;
    }

    if (cpp == 2 && width == 4 && supplied == 4) {
        UWORD* out = (UWORD*)dst;
        for (ULONG row = 0; row < rows; ++row, out += 4) {
            const UBYTE* in = src + row * stride;
            out[0] = readVertexHalf(in);
            out[1] = readVertexHalf(in + 2);
            out[2] = readVertexHalf(in + 4);
            out[3] = readVertexHalf(in + 6);
        }
        return;
    }

    if (cpp == 4) {
        for (ULONG row = 0; row < rows; ++row) {
            const UBYTE* in = src + row * stride;
            for (unsigned k = 0; k < supplied; ++k) {
                ULONG bits;
                __builtin_memcpy(&bits, in + k * 4, sizeof(bits));
                *dst++ = __builtin_bswap32(bits);
            }
            for (unsigned k = supplied; k < width; ++k) {
                *dst++ = k == 3 ? __builtin_bswap32(one) : 0;
            }
        }
    } else if (cpp == 2) {
        UWORD* out = (UWORD*)dst;
        for (ULONG row = 0; row < rows; ++row) {
            const UBYTE* in = src + row * stride;
            for (unsigned k = 0; k < supplied; ++k) {
                UWORD bits;
                __builtin_memcpy(&bits, in + k * 2, sizeof(bits));
                *out++ = __builtin_bswap16(bits);
            }
            for (unsigned k = supplied; k < width; ++k) {
                *out++ = k == 3 ? __builtin_bswap16(one) : 0;
            }
        }
    } else {
        UBYTE* out = (UBYTE*)dst;
        for (ULONG row = 0; row < rows; ++row) {
            const UBYTE* in = src + row * stride;
            for (unsigned k = 0; k < supplied; ++k) {
                *out++ = in[k];
            }
            for (unsigned k = supplied; k < width; ++k) {
                *out++ = k == 3 ? one : 0;
            }
        }
    }
}

/* Each active slot has its own B197 fetch stream. A transient slot is
 * packed once into batch-owned DMA scratch. Zero stride fetches one row
 * for every vertex, including indexed draws with a nonzero vertex ID. */
static unsigned bindVertexStreams(struct Gm206Card* card, struct ProgramBatch* batch,
    const struct NvidiaProgramDraw* draw, const struct NvidiaProgramHandle* program, uint32_t* words)
{
    unsigned prefix = 0;
    if (batch->vertex_layouts && !batch->attribute_defaults) {
        // NVB197 SET_ATTRIBUTE_DEFAULT: generic attributes supply (0,0,0,1).
        words[0] = 0x20010000u | (0x1610 >> 2);
        words[1] = 1u << 2;
        words += 2;
        prefix = 2;
        batch->attribute_defaults = TRUE;
    }

    words[0] = 0x20100000u | (0x1160 >> 2);
    unsigned n = 17;
    for (unsigned i = 0; i < 16; ++i) {
        unsigned width = i < draw->slots ? program->attribute_words[i] : 0;
        const struct Gm206VertexLayout* layout = batch->vertex_layouts ? &batch->vertex_layouts[i] : NULL;
        words[i + 1] = width && layout ? layout->format : vertex_formats[width];
        if (!width) {
            continue;
        }

        if (layout) {
            width = layout->fetched;
        }
        const struct NvidiaVertexInput* input = &batch->inputs[i];
        unsigned cpp = layout ? layout->component_bytes : 4;
        unsigned row_bytes = width * cpp;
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
            if (!input->data || input->first || (!layout && (input->stride & 3))) {
                return 0;
            }
            ULONG rows = input->stride ? draw->vertices : 1;
            unsigned supplied = layout ? layout->supplied : width;
            ULONG one = layout ? layout->one : 0;
            ULONG shape = (cpp << 16) | (supplied << 8) | width;
            struct Gm206StagedSlices* slices = batch->slices;
            struct Gm206StagedVertices* previous = slices ? &slices->vertices[i] : NULL;
            UWORD slot = 1U << i;

            if (previous && (slices->validVertices & slot) && previous->data == input->data &&
                previous->rows == rows && previous->stride == input->stride &&
                previous->shape == shape && previous->one == one) {
                address = previous->address;
            } else {
                uint64_t last = (uint64_t)(rows - 1) * input->stride + (ULONG)input->data + supplied * cpp - 1;
                ULONG* dst;
                if (last > UINT32_MAX || rows > batch->bytes / row_bytes ||
                    !batchSlice(batch, 4, rows * row_bytes, &dst, &address)) {
                    return 0;
                }
                copyVertexRows(dst, (const UBYTE*)input->data, rows, input->stride, cpp, width, supplied, one);
                if (previous) {
                    *previous = (struct Gm206StagedVertices){input->data, address, rows, input->stride, shape, one};
                    slices->validVertices |= slot;
                }
            }

            stride = input->stride ? row_bytes : 0;
        }

        uint64_t limit = address + (uint64_t)(draw->vertices - 1) * stride + row_bytes - 1;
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
    return prefix + n;
}

typedef UWORD AlignedIndexWord __attribute__((may_alias, aligned(2)));

static ULONG indexValue(const UBYTE* address, unsigned bytes)
{
    if (bytes == 1) {
        return *address;
    }
    if (bytes == 2) {
        UWORD value;
        __builtin_memcpy(&value, address, 2);
        return value;
    }
    ULONG value;
    __builtin_memcpy(&value, address, 4);
    return value;
}

// decodeRtgIndices has validated the full range in this binding's buffer.
// Subtracting its minimum from both halves cannot borrow across indices.
static void stageSourceIndices(UWORD* output, const struct Gm206IndexSource* source, ULONG count)
{
    const UBYTE* address = source->values;
    ULONG lowest = source->lowest;
    if (source->width == 2 && !((uintptr_t)address & 1)) {
        const VertexWord* input = (const VertexWord*)address;
        VertexWord* pairs = (VertexWord*)output;
        ULONG bias = (lowest << 16) | lowest;
        for (ULONG i = 0; i < count / 2; ++i) {
            ULONG pair = __builtin_bswap32(input[i] - bias);
            pairs[i] = (pair << 16) | (pair >> 16);
        }

        if (count & 1) {
            const AlignedIndexWord* words = (const AlignedIndexWord*)address;
            output[count - 1] = __builtin_bswap16(words[count - 1] - lowest);
        }
        return;
    }

    for (ULONG i = 0; i < count; ++i, address += source->width) {
        output[i] = __builtin_bswap16(indexValue(address, source->width) - lowest);
    }
}

static BOOL appendProgram(struct Gm206Card* card, struct ProgramBatch* batch,
    const struct Gm206Surface* tiled, struct Gm206Rect rect, struct Gm206GrState* gr)
{
    const struct NvidiaProgramBatchDraw* member = batch->member;
    const struct NvidiaProgramDraw* draw = member->draw;
    struct NvidiaProgramHandle* program = *nativeProgramSlot(card, draw->program);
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
    if (member->indices || batch->source_indices) {
        const struct Gm206IndexSource* source = batch->source_indices;
        struct Gm206StagedSlices* slices = batch->slices;
        struct Gm206StagedIndices* previous = slices ? &slices->indices : NULL;
        if (source && previous && slices->validIndices && previous->source.values == source->values &&
            previous->source.lowest == source->lowest && previous->source.width == source->width &&
            previous->count == member->index_count && previous->vertices == draw->vertices) {
            indices.address = previous->address;
        } else {
            if (member->index_count > batch->bytes / 2 ||
                !batchSlice(batch, 4, member->index_count * 2, &cpu, &indices.address)) {
                return FALSE;
            }

            UWORD* output = (UWORD*)cpu;
            if (source) {
                stageSourceIndices(output, source, member->index_count);
                if (previous) {
                    *previous = (struct Gm206StagedIndices){*source, indices.address, member->index_count, draw->vertices};
                    slices->validIndices = TRUE;
                }
            } else {
                for (ULONG i = 0; i < member->index_count; ++i) {
                    UWORD index = member->indices[i];
                    if (index >= draw->vertices) {
                        return FALSE;
                    }
                    output[i] = __builtin_bswap16(index);
                }
            }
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
    if (ring->failed || ring->lost || ring->issued == UINT64_MAX || !ring->data) {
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
    unsigned count, const uint32_t* prefix, unsigned prefix_count, ULONG* offset)
{
    if (!count || count > GM206_GR_DMA_PUSH_WORDS || prefix_count > GM206_GR_DMA_PUSH_WORDS - count ||
        used > capacity || used > UINT32_MAX - 63) {
        return 0;
    }

    ULONG aligned = (used + 63) & ~63u;
    if (aligned > capacity || prefix_count + count > (capacity - aligned) / sizeof(uint32_t)) {
        return 0;
    }

    uint32_t* dest = (uint32_t*)(data + aligned);
    for (unsigned i = 0; i < prefix_count; ++i) {
        *dest++ = __builtin_bswap32(prefix[i]);
    }
    for (unsigned i = 0; i < count; ++i) {
        dest[i] = __builtin_bswap32(words[i]);
    }

    *offset = aligned;
    return aligned + (prefix_count + count) * sizeof(*dest);
}

static LONG publishAsyncPacket(struct Gm206Card* card, unsigned slot, const struct Gm206DrawBatch* packet,
    ULONG dma_bytes, struct NvidiaBatchFence* fence)
{
    struct ExecBase* SysBase = card->exec;
    struct AsyncRing* ring = &card->async;
    struct AsyncSlot* next = &ring->slots[slot];
    ULONG base = slot * ring->slot_bytes;
    UBYTE* data = ring->data + base;
    ULONG offset = 0;
    ULONG end = stageAsyncCommands(data, ring->slot_bytes, dma_bytes, packet->words, packet->used, NULL, 0, &offset);
    if (!end && packet->used > GM206_GR_PUSH_WORDS) {
        return GM206_PACKET_TOO_LARGE;
    }

    ULONG prepared = end ? end : dma_bytes;
    uint32_t signal = card->gr_queue.fence + asyncFenceOffset(slot);
    BOOL queued = FALSE;

    if (prepared) {
        CachePreDMA(data, &prepared, DMA_ReadFromRAM);
        if (end && prepared != end) {
            CachePostDMA(data, &prepared, DMA_ReadFromRAM);
            if (packet->used > GM206_GR_PUSH_WORDS) {
                return GM206_PACKET_TOO_LARGE;
            }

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

static unsigned reserveUploadSlot(struct Gm206Card* card, unsigned limit, ULONG* reasons)
{
    struct Gm206Uploads* uploads = &card->uploads;
    struct Gm206Queue* queue = &uploads->queue;
    if (!uploads->ready || queue->stalled) {
        ++reasons[UPLOAD_UNAVAILABLE];
        return GM206_UPLOAD_SLOTS;
    }

    // Both queues must retire their previous use of the slot before its
    // release word can be cleared or its CE methods overwritten.
    while (uploads->count) {
        unsigned head = uploads->head;
        if (uploads->readers[head] > card->async.completed) {
            if (uploads->count >= limit) {
                ++reasons[UPLOAD_READER_PENDING];
                return GM206_UPLOAD_SLOTS;
            }
            break;
        }
        if (!completedGm206Packet(queue, &uploads->slots[head], queue->fence + asyncFenceOffset(head))) {
            if (uploads->count >= limit) {
                ++reasons[UPLOAD_COPY_PENDING];
                return GM206_UPLOAD_SLOTS;
            }
            break;
        }
        uploads->head = (head + 1) % GM206_UPLOAD_SLOTS;
        --uploads->count;
    }
    return (uploads->head + uploads->count) % GM206_UPLOAD_SLOTS;
}

static LONG publishUploadedPacket(struct Gm206Card* card, unsigned slot, const struct Gm206DrawBatch* packet,
    ULONG dma_bytes, uint64_t destination, APTR* input_storage, unsigned limit, ULONG* reasons,
    struct NvidiaBatchFence* fence)
{
    struct Gm206Uploads* uploads = &card->uploads;
    struct Gm206Queue* queue = &uploads->queue;
    struct AsyncRing* ring = &card->async;
    struct ExecBase* SysBase = card->exec;
    unsigned index = reserveUploadSlot(card, limit, reasons);
    if (index >= GM206_UPLOAD_SLOTS) {
        return GM206_UPLOAD_UNAVAILABLE;
    }

    if (packet->used <= GM206_INPUT_UPLOAD_WORDS) {
        ++reasons[UPLOAD_GEOMETRY];
        return GM206_UPLOAD_UNAVAILABLE;
    }

    ULONG base = slot * ring->slot_bytes;
    uint32_t copy[GM206_INPUT_UPLOAD_WORDS];
    uint32_t sequence = nextGm206Sequence(queue);
    unsigned semaphore = asyncFenceOffset(index);
    if (!encodeGm206InputUpload(ring->va + base, destination, dma_bytes, queue->fence_va + semaphore,
            sequence, copy, GM206_INPUT_UPLOAD_WORDS)) {
        ++reasons[UPLOAD_GEOMETRY];
        return GM206_UPLOAD_UNAVAILABLE;
    }

    UBYTE* data = ring->data + base;
    ULONG offset = 0;
    // Leave the native packet intact so the existing inline path can safely
    // retry if the CE never receives a doorbell.
    unsigned draw_words = packet->used - GM206_INPUT_UPLOAD_WORDS;
    unsigned command_words = GM206_INPUT_ACQUIRE_WORDS + draw_words;
    // The acquired sequence belongs to the dedicated CE queue, while the
    // final B197 fence still signals the graphics queue's own sequence.
    ULONG end = stageAsyncCommands(data, ring->slot_bytes, dma_bytes, packet->words + GM206_INPUT_UPLOAD_WORDS,
        draw_words, copy + GM206_INPUT_COPY_WORDS, GM206_INPUT_ACQUIRE_WORDS, &offset);
    if (!end) {
        ++reasons[UPLOAD_GEOMETRY];
        return GM206_UPLOAD_UNAVAILABLE;
    }

    ULONG prepared = end;
    CachePreDMA(data, &prepared, DMA_ReadFromRAM);
    if (prepared != end) {
        CachePostDMA(data, &prepared, DMA_ReadFromRAM);
        ++reasons[UPLOAD_DMA];
        return GM206_UPLOAD_UNAVAILABLE;
    }

    if (!enqueueGm206UploadPacket(queue, &uploads->slots[index], index, copy, GM206_INPUT_COPY_WORDS, sequence)) {
        CachePostDMA(data, &prepared, DMA_ReadFromRAM);
        ++reasons[UPLOAD_ENQUEUE];
        return GM206_UPLOAD_UNAVAILABLE;
    }
    ++uploads->count;

    struct AsyncSlot* next = &ring->slots[slot];
    uint32_t signal = card->gr_queue.fence + asyncFenceOffset(slot);
    if (!enqueueGm206MappedPacket(&card->gr_queue, &next->packet, ring->va + base + offset,
            signal, command_words, packet->sequence)) {
        // A live DMA may still read this slot and write its plane. Transfer
        // both to the card for disposal only after both queues are stopped.
        uploads->readers[index] = UINT64_MAX;
        uploads->orphan_slot = slot;
        uploads->orphan_bytes = prepared;
        uploads->orphan_plane = *input_storage;
        *input_storage = NULL;
        ring->lost = TRUE;
        return NVIDIA_QUEUE_REJECTED;
    }

    ++ring->count;
    next->used = prepared;
    uploads->readers[index] = ++ring->issued;
    setFence(fence, card, ring->issued);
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
    struct NvidiaProgramHandle* program = *nativeProgramSlot(card, draw->program);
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
        .data = fence ? ring->data + slot * ring->slot_bytes : (UBYTE*)card->vertex_data,
        .va = fence ? ring->va + slot * ring->slot_bytes : card->gr_context.scratch_va + VERTEX_DATA,
        .bytes = fence ? ring->slot_bytes : card->vertex_bytes, .push = {.words = card->batch_words, .capacity = GM206_GR_PUSH_WORDS,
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

LONG queueGm206Store(struct List *boards, const struct G84RenderCommand *command, struct NvidiaBatchFence *fence)
{
    if (!command || !command->state || command->operation != NVIDIA_RENDER_STORE || !fence)
        return NVIDIA_QUEUE_REJECTED;

    struct Gm206Card *card = renderingCard(boards, command->state->target.surface);
    if (!card)
        return NVIDIA_QUEUE_REJECTED;

    struct ExecBase *SysBase = card->exec;
    struct Gm206Queue *queue = &card->gr_queue;
    ObtainSemaphore(&card->engine_lock);

    unsigned engines = queue->gr_engines;
    unsigned slot;
    LONG result = NVIDIA_QUEUE_REJECTED;
    if (card->gr_ready && card->ce_ready && (engines & (engines - 1))) {
        waitCopyEngine(card);
        result = selectAsyncSlot(card, fence, &slot);
    }

    if (result == NVIDIA_QUEUE_ACCEPTED) {
        struct ProgramBatch batch = {.push = {.words = card->batch_words, .capacity = GM206_GR_PUSH_WORDS,
            .fence = queue->fence_va + asyncFenceOffset(slot), .sequence = nextGm206Sequence(queue)}};
        if (renderCommand(card, command, NULL, NULL, NULL, &batch))
            result = publishAsyncPacket(card, slot, &batch.push, 0, fence);
        else
            result = NVIDIA_QUEUE_REJECTED;

        if (result == NVIDIA_QUEUE_ACCEPTED) {
            // P96 uses WaitBlitter before accessing or retiring card bitmaps.
            card->async.p96_ticket = card->async.issued;
            card->async.p96_pending = TRUE;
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
/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_compiler_port.h"

enum { MAX_SHADER_BYTES = 16 * 1024 * 1024, MAX_COMPILER_PATH = 512 };

struct Gm206CompilerIdentity {
    ULONG volume, key, bytes, days, minutes, ticks;
};

struct Gm206Compiler {
    struct Gm206CompilerMessage* quit;
    struct Gm206CompilerIdentity identity;
    char name[48];
    char executable[2 * MAX_COMPILER_PATH + 3];
};

// RTG3D serializes calls on each binding. Worker arguments must stay alive
// through the reply, but the launch command is only needed during startup.
struct Gm206ShaderWork {
    char command[2 * MAX_COMPILER_PATH + 260];
    char paths[5][48];
    union {
        char launch[2 * MAX_COMPILER_PATH + 3 + 48 + sizeof(" SERVER ")];
        char absolute[5][MAX_COMPILER_PATH + 48];
    };
};

static char* shaderText(char* out, const char* text)
{
    while (*text) {
        *out++ = *text++;
    }
    *out = 0;
    return out;
}

static char* shaderHex(char* out, ULONG number)
{
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < 8; ++i) {
        *out++ = digits[number >> 28];
        number <<= 4;
    }
    *out = 0;
    return out;
}

static BOOL compilerPath(struct DosLibrary* DOSBase, char* escaped, struct Gm206CompilerIdentity* identity)
{
    static const char* const candidates[] = {
        "LIBS:gm206glslc", "C:gm206glslc", "PROGDIR:libs/gm206glslc", "PROGDIR:gm206glslc"
    };
    for (unsigned i = 0; i < sizeof(candidates) / sizeof(*candidates); ++i) {
        BPTR lock = Lock((STRPTR)candidates[i], ACCESS_READ);
        if (!lock) {
            continue;
        }

        char path[MAX_COMPILER_PATH];
        BOOL valid = NameFromLock(lock, (STRPTR)path, sizeof(path));
        struct FileInfoBlock* file = AllocDosObject(DOS_FIB, NULL);
        if (valid && file && Examine(lock, file) && file->fib_DirEntryType < 0) {
            // PFS3's fib_DiskKey changes between locks on the same file.
            const struct FileLock* object = BADDR(lock);
            *identity = (struct Gm206CompilerIdentity){object->fl_Volume, object->fl_Key, file->fib_Size,
                file->fib_Date.ds_Days, file->fib_Date.ds_Minute, file->fib_Date.ds_Tick};
        }
        if (file) {
            FreeDosObject(DOS_FIB, file);
        }
        UnLock(lock);
        if (!valid) {
            continue;
        }

        char* out = escaped;
        *out++ = '"';
        for (const char* ch = path; *ch; ++ch) {
            if (*ch == '\n' || *ch == '\r') {
                return FALSE;
            }
            if (*ch == '*' || *ch == '"' || *ch == '$' || *ch == '`') {
                *out++ = '*';
            }
            *out++ = *ch;
        }
        *out++ = '"';
        *out = 0;
        return TRUE;
    }
    return FALSE;
}

static LONG runShaderCompiler(struct DosLibrary* DOSBase, const char* command, BOOL asynchronous, const char* logPath,
    LONG* secondary)
{
    BPTR input = Open("NIL:", MODE_OLDFILE);
    BPTR output = Open((STRPTR)(logPath ? logPath : "NIL:"), MODE_NEWFILE);
    LONG status = -1;

    if (input && output) {
        struct TagItem tags[] = {{SYS_Input, input}, {SYS_Output, output}, {SYS_Asynch, asynchronous},
            {NP_StackSize, 4UL << 20}, {NP_WindowPtr, (ULONG)-1}, {TAG_DONE, 0}};
        status = SystemTagList((STRPTR)command, tags);
        if (secondary) {
            *secondary = IoErr();
        }
    }
    if (!asynchronous || status == -1) {
        if (input) {
            Close(input);
        }
        if (output) {
            Close(output);
        }
    }
    return status;
}

static BOOL sendShaderRequest(struct ExecBase* SysBase, const char* name, struct Gm206CompilerMessage* message)
{
    Forbid();
    struct MsgPort* port = FindPort((STRPTR)name);
    if (port) {
        PutMsg(port, &message->message);
    }
    Permit();
    return port != NULL;
}

static void stopRtgCompiler(struct ExecBase* SysBase, struct Gm206Compiler** slot)
{
    struct Gm206Compiler* compiler = *slot;
    if (compiler) {
        if (compiler->quit && !sendShaderRequest(SysBase, compiler->name, compiler->quit)) {
            FreeVec(compiler->quit);
        }
        FreeVec(compiler);
        *slot = NULL;
    }
}

static BOOL startRtgCompiler(struct ExecBase* SysBase, struct DosLibrary* DOSBase,
    struct Gm206Compiler* compiler, char* command)
{
    struct MsgPort* rendezvous = CreateMsgPort();
    if (!rendezvous) {
        return FALSE;
    }

    ULONG serial = 0;
    char client[sizeof(compiler->name) + sizeof(".client")];
    Forbid();
    do {
        char* body = shaderHex(shaderText(compiler->name, "NVIDIA.RTG3D."), (ULONG)compiler);
        shaderHex(shaderText(body, "."), serial++);
        shaderText(shaderText(client, compiler->name), ".client");
    } while (FindPort((STRPTR)client) || FindPort((STRPTR)compiler->name));
    rendezvous->mp_Node.ln_Name = client;
    AddPort(rendezvous);
    Permit();

    shaderText(shaderText(shaderText(command, compiler->executable), " SERVER "), compiler->name);
    if (runShaderCompiler(DOSBase, command, TRUE, NULL, NULL) != -1) {
        for (unsigned ticks = 0; ticks < 1500; ticks += 2) {
            Forbid();
            BOOL ready = FindPort((STRPTR)compiler->name) != NULL;
            Permit();
            if (ready) {
                break;
            }
            Delay(2);
        }
    }

    // The worker checks this rendezvous before publishing its service port.
    Forbid();
    BOOL ready = FindPort((STRPTR)compiler->name) != NULL;
    RemPort(rendezvous);
    Permit();
    DeleteMsgPort(rendezvous);
    return ready;
}

static BOOL sameCompilerFile(const struct Gm206CompilerIdentity* a, const struct Gm206CompilerIdentity* b)
{
    return a->volume == b->volume && a->key == b->key && a->bytes == b->bytes && a->days == b->days &&
        a->minutes == b->minutes && a->ticks == b->ticks;
}

static BOOL sameCompiler(const struct Gm206Compiler* compiler, const struct Gm206CompilerIdentity* identity,
    const char* path)
{
    if (!sameCompilerFile(&compiler->identity, identity)) {
        return FALSE;
    }
    const char* actual = compiler->executable;
    while (*actual && *actual == *path) {
        ++actual;
        ++path;
    }
    return *actual == *path;
}

static BOOL workerCompile(struct ExecBase* SysBase, struct DosLibrary* DOSBase, struct Gm206Compiler** slot,
    struct Gm206ShaderWork* work, const struct Gm206CompilerIdentity* identity, const char* profile,
    unsigned files, const char* directory, LONG* status)
{
    const char* path = work->command;
    if (*slot && (!identity->bytes || !sameCompiler(*slot, identity, path))) {
        stopRtgCompiler(SysBase, slot);
    }
    if (!identity->bytes) {
        return FALSE;
    }
    if (!*slot) {
        struct Gm206Compiler* compiler = AllocVec(sizeof(*compiler), MEMF_PUBLIC | MEMF_CLEAR);
        if (!compiler) {
            return FALSE;
        }
        compiler->identity = *identity;
        shaderText(compiler->executable, path);

        // The standalone compiler predates the worker protocol. Probe each
        // executable once instead of waiting for an unavailable port per link.
        shaderText(shaderText(work->launch, path), " SERVER?");
        LONG secondary = 0;
        LONG capability = runShaderCompiler(DOSBase, work->launch, FALSE, NULL, &secondary);
        if (capability != RETURN_OK) {
            // The legacy compiler returns RETURN_FAIL for an unknown command.
            // A DOS launch error says nothing about the executable's protocol.
            if (capability == RETURN_FAIL && !secondary) {
                *slot = compiler;
            } else {
                FreeVec(compiler);
            }
            return FALSE;
        }

        compiler->quit = AllocVec(sizeof(*compiler->quit), MEMF_PUBLIC | MEMF_CLEAR);
        if (!compiler->quit) {
            FreeVec(compiler);
            return FALSE;
        }
        compiler->quit->message.mn_Length = sizeof(*compiler->quit);
        compiler->quit->operation = GM206_QUIT;
        if (!startRtgCompiler(SysBase, DOSBase, compiler, work->launch)) {
            FreeVec(compiler->quit);
            FreeVec(compiler);
            return FALSE;
        }
        *slot = compiler;
    }
    if (!(*slot)->quit) {
        return FALSE;
    }

    BPTR lock = Lock((STRPTR)directory, ACCESS_READ);
    if (!lock) {
        return FALSE;
    }
    char (*absolute)[MAX_COMPILER_PATH + 48] = work->absolute;
    BOOL ok = NameFromLock(lock, (STRPTR)absolute[0], MAX_COMPILER_PATH);
    UnLock(lock);
    if (!ok) {
        return FALSE;
    }

    struct MsgPort* reply = CreateMsgPort();
    if (!reply) {
        return FALSE;
    }

    struct Gm206CompilerMessage request = {.message.mn_ReplyPort = reply, .message.mn_Length = sizeof(request),
        .operation = GM206_COMPILE, .argc = 2 + files, .args = {"gm206glslc", profile + 1}};
    for (unsigned i = 1; i <= files; ++i) {
        shaderText(absolute[i], absolute[0]);
    }
    for (unsigned i = 0; i <= files; ++i) {
        STRPTR leaf = FilePart((STRPTR)work->paths[i < files ? i : 4]);
        if (!AddPart((STRPTR)absolute[i], leaf, sizeof(absolute[i]))) {
            DeleteMsgPort(reply);
            return FALSE;
        }
        if (i < files) {
            request.args[i + 2] = absolute[i];
        }
    }
    request.log_path = absolute[files];
    BOOL sent = sendShaderRequest(SysBase, (*slot)->name, &request);
    if (sent) {
        WaitPort(reply);
        GetMsg(reply);
        *status = request.result;
    } else {
        stopRtgCompiler(SysBase, slot);
    }
    DeleteMsgPort(reply);
    return sent;
}

static BOOL saveShader(struct DosLibrary* DOSBase, const char* path, const struct RTG3DShaderSource* shader)
{
    BPTR file = Open((STRPTR)path, MODE_NEWFILE);
    if (!file) {
        return FALSE;
    }

    BOOL ok = Write(file, (APTR)shader->source, shader->length) == (LONG)shader->length;
    return Close(file) && ok;
}

static BOOL createShaderDirectory(struct ExecBase* SysBase, struct DosLibrary* DOSBase, char directory[32])
{
    char* sequence = shaderText(shaderHex(shaderText(directory, "T:RTGGL-"), (ULONG)FindTask(NULL)), "-");
    ULONG instance = 0;
    BPTR lock;

    do {
        shaderHex(sequence, instance++);
        lock = CreateDir((STRPTR)directory);
    } while (!lock && instance && IoErr() == ERROR_OBJECT_EXISTS);

    if (!lock) {
        return FALSE;
    }
    UnLock(lock);
    return TRUE;
}

// Retain compiler output across context recreation. Never share GPU handles,
// uniforms or any other mutable program state between clients.
struct CachedShader {
    struct Node node;
    UBYTE* binary;
    ULONG bytes, keyBytes;
    struct Gm206CompilerIdentity compiler;
    ULONG version, vertexBytes, fragmentBytes;
    BOOL statusOnly;
    UBYTE key[];
};

static void trimShaderCache(struct ExecBase* SysBase, struct ShaderCache* cache, ULONG limit)
{
    while (cache->bytes > limit || cache->count > 512) {
        struct CachedShader* entry = (APTR)RemTail(&cache->entries);
        cache->bytes -= sizeof(*entry) + entry->keyBytes + entry->bytes;
        --cache->count;
        FreeVec(entry->binary);
        FreeVec(entry);
    }
}

// Use the compiler's existing file identity and the complete inputs. Stage
// lengths distinguish a validation request from a link and delimit the text.
static struct CachedShader* shaderKey(struct Gm206Card* card, const struct Gm206CompilerIdentity* compiler,
    const char* path, ULONG version, const struct RTG3DShaderSource* vertex, const struct RTG3DShaderSource* fragment,
    const struct RTG3DAttribBinding* bindings, ULONG count)
{
    struct ExecBase* SysBase = card->exec;
    ULONG vertexBytes = vertex ? vertex->length : 0;
    ULONG fragmentBytes = fragment ? fragment->length : 0;
    ULONG pathBytes = 1;
    while (path[pathBytes - 1]) {
        ++pathBytes;
    }

    // Leave unusually large inputs on the normal compiler path.
    enum { MAX_KEY = 256 * 1024 };
    ULONG size = pathBytes + vertexBytes + fragmentBytes;
    if (!compiler->bytes || size > MAX_KEY || count > 256) {
        return NULL;
    }
    for (ULONG i = 0; i < count; ++i) {
        if (size > MAX_KEY - 2) {
            return NULL;
        }
        size += 2;
        for (const char* name = bindings[i].name; *name; ++name) {
            if (++size > MAX_KEY) {
                return NULL;
            }
        }
    }

    ULONG total = sizeof(struct CachedShader) + size;
    if (total > card->shaders.limit) {
        return NULL;
    }
    struct CachedShader* entry = AllocVec(total, MEMF_PUBLIC | MEMF_FAST);
    if (!entry) {
        return NULL;
    }
    entry->binary = NULL;
    entry->bytes = 0;
    entry->keyBytes = size;
    entry->compiler = *compiler;
    entry->version = version;
    entry->vertexBytes = vertexBytes;
    entry->fragmentBytes = fragmentBytes;
    entry->statusOnly = FALSE;

    UBYTE* next = entry->key;
    CopyMem((APTR)path, next, pathBytes);
    next += pathBytes;
    if (vertex) {
        CopyMem((APTR)vertex->source, next, vertexBytes);
        next += vertexBytes;
    }
    if (fragment) {
        CopyMem((APTR)fragment->source, next, fragmentBytes);
        next += fragmentBytes;
    }
    for (ULONG i = 0; i < count; ++i) {
        *next++ = bindings[i].location;
        next = (UBYTE*)shaderText((char*)next, bindings[i].name) + 1;
    }
    return entry;
}

static BOOL sameShader(const struct CachedShader* a, const struct CachedShader* b)
{
    if (a->statusOnly != b->statusOnly || a->keyBytes != b->keyBytes ||
        a->version != b->version || a->vertexBytes != b->vertexBytes ||
        a->fragmentBytes != b->fragmentBytes || !sameCompilerFile(&a->compiler, &b->compiler)) {
        return FALSE;
    }
    for (ULONG i = 0; i < a->keyBytes; ++i) {
        if (a->key[i] != b->key[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

static BOOL findShader(struct Gm206Card* card, const struct CachedShader* key, UBYTE** data, ULONG* bytes)
{
    if (!key) {
        return FALSE;
    }

    struct ExecBase* SysBase = card->exec;
    struct ShaderCache* cache = &card->shaders;
    BOOL found = FALSE;
    ObtainSemaphore(&cache->lock);
    for (struct Node* node = cache->entries.lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct CachedShader* entry = (APTR)node;
        if (!sameShader(entry, key)) {
            continue;
        }

        if (entry->bytes) {
            *data = AllocVec(entry->bytes, MEMF_PUBLIC);
            if (!*data) {
                break;
            }
            CopyMem(entry->binary, *data, entry->bytes);
            *bytes = entry->bytes;
        }
        Remove(node);
        AddHead(&cache->entries, node);
        found = TRUE;
        break;
    }
    ReleaseSemaphore(&cache->lock);
    return found;
}

static void rememberShader(struct Gm206Card* card, struct CachedShader* entry, const UBYTE* data, ULONG bytes)
{
    if (!entry) {
        return;
    }
    struct ExecBase* SysBase = card->exec;
    struct ShaderCache* cache = &card->shaders;
    ULONG total = sizeof(*entry) + entry->keyBytes + bytes;
    if (total > cache->limit) {
        FreeVec(entry);
        return;
    }
    if (bytes) {
        entry->binary = AllocVec(bytes, MEMF_PUBLIC | MEMF_FAST);
        if (!entry->binary) {
            FreeVec(entry);
            return;
        }
        CopyMem((APTR)data, entry->binary, bytes);
        entry->bytes = bytes;
    }

    ObtainSemaphore(&cache->lock);
    AddHead(&cache->entries, &entry->node);
    cache->bytes += total;
    ++cache->count;
    trimShaderCache(SysBase, cache, cache->limit);
    ReleaseSemaphore(&cache->lock);
}

static LONG validateSharedGlsl(struct Gm206Card* card, struct Gm206Compiler** worker,
    struct Gm206ShaderWork* work, const struct RTG3DShaderSource* source, ULONG version, char* log, ULONG logSize)
{
    struct ExecBase* SysBase = card->exec;
    if (logSize && !log) {
        return RTG3D_INVALID;
    }
    if (logSize) {
        log[0] = 0;
    }
    if (!source || !source->source || !source->length || source->length > MAX_SHADER_BYTES) {
        return RTG3D_INVALID;
    }

    const char* leaf;
    switch (source->stage) {
        case RTG3D_VERTEX_SHADER: leaf = "/shader.vert"; break;
        case RTG3D_FRAGMENT_SHADER: leaf = "/shader.frag"; break;
        default: return RTG3D_UNSUPPORTED;
    }
    const char* profile;
    switch (version) {
        case 100: profile = " CHECK100"; break;
        case 300: profile = " CHECK300"; break;
        case 310: profile = " CHECK310"; break;
        default: return RTG3D_UNSUPPORTED;
    }

    struct DosLibrary* DOSBase = (APTR)OpenLibrary("dos.library", 37);
    if (!DOSBase) {
        return RTG3D_UNSUPPORTED;
    }

    char* command = work->command;
    struct Gm206CompilerIdentity identity = {0};
    char directory[32];
    if (!compilerPath(DOSBase, command, &identity)) {
        CloseLibrary((APTR)DOSBase);
        return RTG3D_UNSUPPORTED;
    }
    struct CachedShader* key = shaderKey(card, &identity, command, version,
        source->stage == RTG3D_VERTEX_SHADER ? source : NULL,
        source->stage == RTG3D_FRAGMENT_SHADER ? source : NULL, NULL, 0);
    // The capability probe needs only the result. Never reuse that result
    // when the application requests diagnostics, even for identical source.
    if (key) {
        key->statusOnly = logSize <= 1;
    }

    if (findShader(card, key, NULL, NULL)) {
        FreeVec(key);
        CloseLibrary((APTR)DOSBase);
        return RTG3D_OK;
    }
    if (!createShaderDirectory(SysBase, DOSBase, directory)) {
        FreeVec(key);
        CloseLibrary((APTR)DOSBase);
        return RTG3D_UNSUPPORTED;
    }

    char (*paths)[48] = work->paths;
    shaderText(shaderText(paths[0], directory), leaf);
    shaderText(shaderText(paths[4], directory), "/compiler.log");
    LONG status = RTG3D_UNSUPPORTED;

    if (saveShader(DOSBase, paths[0], source)) {
        LONG result;
        if (!workerCompile(SysBase, DOSBase, worker, work, &identity, profile, 1, directory, &result)) {
            char* tail = command;
            while (*tail) {
                ++tail;
            }
            shaderText(shaderText(shaderText(tail, profile), " "), paths[0]);
            result = runShaderCompiler(DOSBase, command, FALSE, paths[4], NULL);
        }

        if (result == RETURN_OK) {
            status = RTG3D_OK;
        } else if (result == RETURN_ERROR) {
            status = RTG3D_INVALID;
        }

        if (logSize <= 1 && status == RTG3D_OK) {
            rememberShader(card, key, NULL, 0);
            key = NULL;
        } else if (logSize > 1) {
            BPTR file = Open((STRPTR)paths[4], MODE_OLDFILE);
            if (file) {
                ULONG available = logSize - 1;
                LONG bytes = Read(file, log, available > MAX_SHADER_BYTES ? MAX_SHADER_BYTES : available);
                log[bytes > 0 ? bytes : 0] = 0;
                Close(file);
                // Preserve warnings and diagnostics even for valid shaders.
                if (!bytes && status == RTG3D_OK) {
                    rememberShader(card, key, NULL, 0);
                    key = NULL;
                }
            }
        }
    }

    FreeVec(key);
    DeleteFile((STRPTR)paths[0]);
    DeleteFile((STRPTR)paths[4]);
    DeleteFile((STRPTR)directory);
    CloseLibrary((APTR)DOSBase);
    return status;
}

static ULONG shaderIdentifierLength(const char* name)
{
    ULONG n = 0;
    while (name[n]) {
        unsigned c = (UBYTE)name[n];
        BOOL letter = c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        if (!letter && (!n || c < '0' || c > '9')) {
            return 0;
        }
        ++n;
    }
    return n;
}

static BOOL saveBindings(struct DosLibrary* DOSBase, const char* path,
    const struct RTG3DAttribBinding* bindings, ULONG count)
{
    BPTR file = Open((STRPTR)path, MODE_NEWFILE);
    if (!file) {
        return FALSE;
    }

    BOOL ok = TRUE;
    for (ULONG i = 0; i < count && ok; ++i) {
        const struct RTG3DAttribBinding* binding = &bindings[i];
        ULONG n = shaderIdentifierLength(binding->name);
        if (!n) {
            // Such a name cannot match an active GLSL attribute.
            continue;
        }

        char location[] = {'1', '0' + binding->location % 10, ' '};
        unsigned first = binding->location < 10;
        LONG bytes = sizeof(location) - first;
        ok = Write(file, location + first, bytes) == bytes &&
            Write(file, (APTR)binding->name, n) == (LONG)n && Write(file, "\n", 1) == 1;
    }
    return Close(file) && ok;
}

static LONG readShaderBinary(struct ExecBase* SysBase, struct DosLibrary* DOSBase, const char* path,
    UBYTE** data, ULONG* bytes)
{
    BPTR file = Open((STRPTR)path, MODE_OLDFILE);
    if (!file) {
        return RTG3D_INVALID;
    }

    LONG status = RTG3D_INVALID;
    LONG length = Seek(file, 0, OFFSET_END) >= 0 ? Seek(file, 0, OFFSET_BEGINNING) : -1;
    if (length > 0 && length <= MAX_SHADER_BYTES) {
        UBYTE* buffer = AllocVec(length, MEMF_PUBLIC);
        if (!buffer) {
            status = RTG3D_NO_MEMORY;
        } else if (Read(file, buffer, length) == length) {
            *data = buffer;
            *bytes = length;
            status = RTG3D_OK;
        } else {
            FreeVec(buffer);
        }
    }
    Close(file);
    return status;
}

static LONG compileSharedGlsl(struct Gm206Card* card, struct Gm206Compiler** worker,
    struct Gm206ShaderWork* work, const struct RTG3DProgramInfo* info,
    UBYTE** data, ULONG* bytes, struct CachedShader** pending)
{
    struct ExecBase* SysBase = card->exec;
    if (!info || info->size < offsetof(struct RTG3DProgramInfo, attribBindingCount) ||
        !info->sources || info->sourceCount != 2) {
        return RTG3D_INVALID;
    }

    const char* profile;
    switch (info->glslVersion) {
        case 100: profile = " ES100"; break;
        case 300: profile = " ES300"; break;
        case 310: profile = " ES310"; break;
        case 320: profile = " ES320"; break;
        default: return RTG3D_UNSUPPORTED;
    }

    const struct RTG3DShaderSource* stages[2] = {0};
    for (ULONG i = 0; i < info->sourceCount; ++i) {
        const struct RTG3DShaderSource* src = &info->sources[i];
        if (src->stage != RTG3D_VERTEX_SHADER && src->stage != RTG3D_FRAGMENT_SHADER) {
            return RTG3D_UNSUPPORTED;
        }
        unsigned stage = src->stage == RTG3D_FRAGMENT_SHADER;
        if (stages[stage] || !src->length || src->length > MAX_SHADER_BYTES || !src->source) {
            return RTG3D_INVALID;
        }
        stages[stage] = src;
    }

    ULONG count = info->size >= sizeof(*info) ? info->attribBindingCount : 0;
    if (count && !info->attribBindings) {
        return RTG3D_INVALID;
    }
    for (ULONG i = 0; i < count; ++i) {
        if (!info->attribBindings[i].name || info->attribBindings[i].location >= 16) {
            return RTG3D_INVALID;
        }
    }

    struct DosLibrary* DOSBase = (APTR)OpenLibrary("dos.library", 37);
    if (!DOSBase) {
        return RTG3D_UNSUPPORTED;
    }
    char* command = work->command;
    struct Gm206CompilerIdentity identity = {0};
    if (!compilerPath(DOSBase, command, &identity)) {
        CloseLibrary((APTR)DOSBase);
        return RTG3D_UNSUPPORTED;
    }

    struct CachedShader* key = shaderKey(card, &identity, command, info->glslVersion, stages[0], stages[1],
        count ? info->attribBindings : NULL, count);
    if (findShader(card, key, data, bytes)) {
        FreeVec(key);
        CloseLibrary((APTR)DOSBase);
        return RTG3D_OK;
    }

    char directory[32];
    if (!createShaderDirectory(SysBase, DOSBase, directory)) {
        FreeVec(key);
        CloseLibrary((APTR)DOSBase);
        return RTG3D_INVALID;
    }

    static const char* const leaves[] = {"/vs.vert", "/fs.frag", "/bindings", "/program.nvgp", "/compiler.log"};
    char (*paths)[48] = work->paths;
    for (unsigned i = 0; i < 5; ++i) {
        shaderText(shaderText(paths[i], directory), leaves[i]);
    }

    LONG status = RTG3D_INVALID;
    if (saveShader(DOSBase, paths[0], stages[0]) && saveShader(DOSBase, paths[1], stages[1]) &&
        saveBindings(DOSBase, paths[2], info->attribBindings, count)) {
        LONG result;
        if (!workerCompile(SysBase, DOSBase, worker, work, &identity, profile, 4, directory, &result)) {
            char* tail = command;
            while (*tail) {
                ++tail;
            }
            tail = shaderText(tail, profile);
            for (unsigned i = 0; i < 4; ++i) {
                tail = shaderText(shaderText(tail, " "), paths[i]);
            }
            result = runShaderCompiler(DOSBase, command, FALSE, NULL, NULL);
        }
        if (result == RETURN_OK) {
            status = readShaderBinary(SysBase, DOSBase, paths[3], data, bytes);
        }
    }

    if (status == RTG3D_OK) {
        *pending = key;
    } else {
        FreeVec(key);
    }
    for (unsigned i = 0; i < 5; ++i) {
        DeleteFile((STRPTR)paths[i]);
    }
    DeleteFile((STRPTR)directory);
    CloseLibrary((APTR)DOSBase);
    return status;
}
/* SPDX-License-Identifier: MPL-2.0 */

#include <dos/dosextens.h>

#ifdef RTG3D_RESOURCE_CACHE
enum { RESOURCE_CACHE_SIZE = 64 };
#endif

#ifdef RTG3D_LOOKUP_PROFILE
struct Gm206LookupProfile {
    ULONG requests;
    ULONG hits;
    ULONG visited;
};

static void saveLookupProfile(struct Gm206Card* card, const struct Gm206LookupProfile* profile)
{
    struct ExecBase* SysBase = card->exec;
    struct DosLibrary* DOSBase = (APTR)OpenLibrary("dos.library", 37);
    if (!DOSBase) {
        return;
    }

    BPTR file = Open("T:GTX960-RTG3D-lookup.profile", MODE_READWRITE);
    if (file) {
        Seek(file, 0, OFFSET_END);
        Write(file, profile, sizeof(*profile));
        Close(file);
    }
    CloseLibrary((APTR)DOSBase);
}
#endif

struct Gm206RtgDraw {
    struct G84RenderState target;
    struct Gm206Surface imagePlane;
    const struct Gm206Surface* plane;
    struct Gm206RtgResource* targetImage;
    ULONG pendingImageWrites;
    BOOL needsTextureBarrier;
    struct Gm206GrState raster;
    struct Gm206Rect clip;
    struct NvidiaProgramDraw draw;
    struct NvidiaProgramBatchDraw command;
    struct NvidiaVertexInput inputs[16];
    struct Gm206VertexLayout layouts[16];
    struct NvidiaProgramSamplers samplers;
    struct NvidiaSampler2D textures[2][16];
    const struct Gm206MipImage* images[2][16];
    struct Gm206IndexSource indices;
};

struct Gm206Binding {
    struct Gm206Card* card;
    struct Gm206Binding* deferred;
    struct Library* p96;
    APTR storage;
    struct Gm206Surface drawable;
    BOOL msaa4;
    APTR inputStorage;
    uint64_t inputAddress;
    unsigned uploadSlots;
    ULONG uploaded, inlineUploads;
    ULONG uploadFallback[UPLOAD_REASON_COUNT];
    APTR depthStorage;
    uint64_t depthAddress;
    uint32_t depthPitch;
    RTG3DFence issued;
    RTG3DFence retired;
    volatile RTG3DFence pinned;
    struct BitMap* unsafeBitmap;
    LONG unsafeLock;
    APTR unsafeReadback;
    uint64_t tickets[ASYNC_SLOTS];
    struct MsgPort* presentPort;
    struct SignalSemaphore bitmapPin;
    struct SignalSemaphore workerLifetime;
    struct Gm206RtgProgram* programs;
    struct Gm206RtgResource* resources;
    struct Gm206RtgStream* retiredStreams;
    struct Gm206MipImage* retiredImages;
#ifdef RTG3D_COMPILER_WORKER
    struct Gm206Compiler* compiler;
    enum { SHADER_UNCHECKED, SHADER_UNAVAILABLE, SHADER_AVAILABLE } shaderValidation;
#endif
    RTG3DHandle nextHandle;
    struct Gm206StagedSlices stagedSlices;
    // Keep transient compiler and draw data off the calling application's stack.
    union {
        struct Gm206ShaderWork shader;
        struct Gm206RtgDraw draw;
    } work;
#ifdef RTG3D_RESOURCE_CACHE
    struct Gm206RtgResource* resource_cache[RESOURCE_CACHE_SIZE];
#endif
#ifdef RTG3D_LOOKUP_PROFILE
    struct Gm206LookupProfile lookup_profile;
#endif
};

static unsigned uploadSlotLimit(struct ExecBase* SysBase)
{
    struct DosLibrary* DOSBase = (APTR)OpenLibrary("dos.library", 37);
    if (!DOSBase) {
        return FALSE;
    }

    char mode[2];
    LONG length = GetVar((STRPTR)"NvidiaUploadOverlap", mode, sizeof(mode), GVF_GLOBAL_ONLY);
    CloseLibrary((APTR)DOSBase);
    if (length == 1) {
        if (mode[0] == '0') {
            return 0;
        }
        if (mode[0] == '4') {
            return GM206_CE_PACKET_SLOTS;
        }
    }
    return GM206_UPLOAD_SLOTS;
}

static void saveUploadProfile(const struct Gm206Binding* binding)
{
    struct ExecBase* SysBase = binding->card->exec;
    struct DosLibrary* DOSBase = (APTR)OpenLibrary("dos.library", 37);
    if (DOSBase) {
        BPTR file = Open("T:GTX960-Upload.profile", MODE_READWRITE);
        if (file) {
            ULONG record[5 + UPLOAD_REASON_COUNT] = {binding->uploadSlots != 0, binding->uploaded,
                binding->inlineUploads, binding->issued, binding->uploadSlots};
            for (unsigned i = 0; i < UPLOAD_REASON_COUNT; ++i) {
                record[5 + i] = binding->uploadFallback[i];
            }
            Seek(file, 0, OFFSET_END);
            Write(file, record, sizeof(record));
            Close(file);
        }
        CloseLibrary((APTR)DOSBase);
    }
}

static LONG createRtgProgram(APTR context, const struct RTG3DProgramInfo* info, RTG3DHandle* handle);
static VOID destroyRtgProgram(APTR context, RTG3DHandle handle);
static LONG reflectRtgProgram(APTR context, RTG3DHandle handle, ULONG interface, ULONG index,
    char* name, ULONG length, struct RTG3DReflection* reflection);
static LONG createRtgResource(APTR context, const struct RTG3DResourceInfo* info, RTG3DHandle* handle);
static VOID destroyRtgResource(APTR context, RTG3DHandle handle);
static LONG uploadRtgResource(APTR context, const struct RTG3DTransfer* transfer);
static LONG readRtgResource(APTR context, const struct RTG3DTransfer* transfer);
static struct Gm206RtgResource* findRtgResource(struct Gm206Binding* binding, RTG3DHandle handle);
static LONG prepareRtgTarget(struct Gm206Binding* binding, const struct RTG3DTarget* target,
    struct Gm206Surface* surface, struct Gm206RtgResource** image, BOOL prepare);
static void recordRtgTargetWrite(struct Gm206RtgResource* resource);
static void releaseRtgObjects(struct Gm206Binding* binding);
static LONG submitRtgDraws(struct Gm206Binding* binding, const struct RTG3DCommand* commands,
    ULONG count, RTG3DFence* fence, BOOL clearDepth);

enum PresentRequestType { PRESENT_START, PRESENT_COPY, PRESENT_STOP };

struct PresentRequest {
    struct Message message;
    enum PresentRequestType type;
    struct Gm206Binding* binding;
    struct RTG3DPresentInfo info;
    LONG status;
    RTG3DFence fence;
};

static LONG sendPresentRequest(struct Gm206Binding* binding, struct MsgPort* port, struct MsgPort* reply,
    struct PresentRequest* request)
{
    struct ExecBase* SysBase = binding->card->exec;
    request->message.mn_Length = sizeof(*request);
    request->message.mn_ReplyPort = reply;
    request->binding = binding;
    PutMsg(port, &request->message);
    WaitPort(reply);
    GetMsg(reply);
    return request->status;
}

static LONG presentRequest(struct Gm206Binding* binding, struct PresentRequest* request)
{
    struct ExecBase* SysBase = binding->card->exec;
    struct MsgPort* reply = CreateMsgPort();
    if (!reply) {
        return RTG3D_NO_MEMORY;
    }

    LONG status = sendPresentRequest(binding, binding->presentPort, reply, request);
    DeleteMsgPort(reply);
    return status;
}

static void runPresentWorker(void);

static BOOL startPresentWorker(struct Gm206Binding* binding)
{
    struct ExecBase* SysBase = binding->card->exec;
    struct MsgPort* reply = CreateMsgPort();
    if (!reply) {
        return FALSE;
    }
    struct DosLibrary* DOSBase = (APTR)OpenLibrary("dos.library", 37);
    if (!DOSBase) {
        DeleteMsgPort(reply);
        return FALSE;
    }

    struct Process* worker = CreateNewProcTags(NP_Entry, (ULONG)runPresentWorker, NP_Name, (ULONG)"GTX 960 present",
        NP_StackSize, 16384, NP_CopyVars, FALSE, TAG_DONE);
    CloseLibrary((APTR)DOSBase);
    LONG status = RTG3D_NO_MEMORY;
    if (worker) {
        struct PresentRequest start = {.type = PRESENT_START};
        status = sendPresentRequest(binding, &worker->pr_MsgPort, reply, &start);
    }
    DeleteMsgPort(reply);
    return status == RTG3D_OK;
}

static APTR allocateBindingPlane(struct Gm206Card* card, unsigned width, unsigned height, unsigned cpp,
    uint32_t* pitch, uint64_t* address, uint64_t* bytes)
{
    struct BoardInfo* bi = card->board;
    ULONG row = (width * cpp + 63) & ~63UL;
    ULONG size = row * ((height + 7) & ~7UL);
    if (size > bi->MemorySize || bi->MemorySize - size < 4095) {
        return NULL;
    }

    APTR storage = bi->AllocCardMem(bi, size + 4095, FALSE, FALSE, 0, NULL, RGBFB_NONE);
    if (!storage) {
        return NULL;
    }

    APTR aligned = (APTR)(((ULONG)storage + 4095) & ~4095UL);
    if (!renderPlane(card, aligned, width, height, cpp, pitch, address, bytes)) {
        bi->FreeCardMem(bi, storage);
        return NULL;
    }
    return storage;
}

static LONG openBinding(APTR board, const struct RTG3DOpenInfo* info, APTR* context)
{
    const struct RTG3DMultisampleOpenInfo* request = (const void*)info;
    ULONG samples = info->size >= sizeof(*request) ? request->samples : 1;
    if (samples > 1 && samples != 4) {
        return RTG3D_UNSUPPORTED;
    }

    struct Gm206Card* card = board;
    struct ExecBase* SysBase = card->exec;
    struct Library* P96Base = OpenLibrary("Picasso96API.library", 2);
    if (!P96Base) {
        return RTG3D_NO_PROVIDER;
    }

    struct RenderInfo surface;
    LONG lock = p96LockBitMap(info->bitmap, (UBYTE*)&surface, sizeof(surface));
    if (!lock) {
        CloseLibrary(P96Base);
        return RTG3D_INVALID;
    }

    ULONG width = p96GetBitMapAttr(info->bitmap, P96BMA_WIDTH);
    ULONG height = p96GetBitMapAttr(info->bitmap, P96BMA_HEIGHT);
    ULONG base = p96GetBitMapAttr(info->bitmap, P96BMA_BOARDMEMBASE);
    p96UnlockBitMap(info->bitmap, lock);

    if (info->size >= sizeof(*info) && (info->drawableWidth || info->drawableHeight)) {
        if (info->drawableWidth > width || info->drawableHeight > height) {
            CloseLibrary(P96Base);
            return RTG3D_INVALID;
        }
        width = info->drawableWidth;
        height = info->drawableHeight;
    }

    unsigned cpp = surface.RGBFormat == RGBFB_R5G6B5PC ? 2 : surface.RGBFormat == RGBFB_B8G8R8A8 ? 4 : 0;
    if (base != (ULONG)card->board->MemoryBase || !width || !height || width > 2048 || height > 4096 || !cpp) {
        CloseLibrary(P96Base);
        return RTG3D_INVALID;
    }

    struct Gm206Binding* binding = AllocVec(sizeof(*binding), MEMF_PUBLIC | MEMF_CLEAR);
    if (!binding) {
        CloseLibrary(P96Base);
        return RTG3D_NO_MEMORY;
    }

    struct Gm206Surface* drawable = &binding->drawable;
    binding->msaa4 = samples == 4;
    unsigned scale = binding->msaa4 ? 2 : 1;
    binding->storage = allocateBindingPlane(card, width * scale, height * scale, cpp,
        &drawable->pitch, &drawable->address, &drawable->bytes);
    if (!binding->storage) {
        FreeVec(binding);
        CloseLibrary(P96Base);
        return RTG3D_NO_MEMORY;
    }

    drawable->address += GM206_COLOR_VA;
    drawable->width = width;
    drawable->height = height;
    drawable->format = cpp == 2 ? GM206_R5G6B5 : GM206_A8R8G8B8;
    binding->card = card;
    binding->p96 = P96Base;
    InitSemaphore(&binding->bitmapPin);
    InitSemaphore(&binding->workerLifetime);
    if (!startPresentWorker(binding)) {
        card->board->FreeCardMem(card->board, binding->storage);
        FreeVec(binding);
        CloseLibrary(P96Base);
        return RTG3D_NO_MEMORY;
    }
    // Keep an independent VRAM slice for each in-flight command packet.
    // The existing system-memory ring remains the allocation fallback.
    uint32_t input_pitch;
    uint64_t input_bytes;
    ULONG slot_bytes = card->async.slot_bytes;
    if (card->async.data) {
        binding->inputStorage = allocateBindingPlane(card, 1024, ASYNC_SLOTS * slot_bytes / 4096,
            4, &input_pitch, &binding->inputAddress, &input_bytes);
    }

    const char* stage = "registered";
    if (binding->inputStorage) {
        binding->uploadSlots = card->uploads.ready ? uploadSlotLimit(SysBase) : 0;
        stage = slot_bytes == WIDE_SLOT_BYTES ? "registered with wide VRAM inputs" : "registered with VRAM inputs";
    }
    reportProviderStage(card, (CONST_STRPTR)stage);
    *context = binding;
    return RTG3D_OK;
}

static void reapBinding(struct Gm206Binding* binding)
{
    reapAsync(binding->card);

    while (binding->retired < binding->issued &&
        binding->tickets[binding->retired % ASYNC_SLOTS] <= binding->card->async.completed) {
        ++binding->retired;
    }
}

// A retired image is no longer visible to callers. Keep its storage until
// the last packet that could reference it has completed. Only allocation
// pressure and teardown may wait, and only through this binding's ticket.
static void reapRtgImages(struct Gm206Binding* binding, BOOL drain)
{
    struct Gm206MipImage* image = binding->retiredImages;
    if (!image) {
        return;
    }

    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;
    ObtainSemaphore(&card->engine_lock);
    if (drain && card->async.count && image->after > card->async.completed) {
        waitAsync(card, image->after);
    }
    uint64_t completed = card->async.count ? card->async.completed : UINT64_MAX;
    ReleaseSemaphore(&card->engine_lock);

    // Tickets are newest first. Picasso96 can reenter the driver on free.
    struct Gm206MipImage** slot = &binding->retiredImages;
    while (*slot && (*slot)->after > completed) {
        slot = &(*slot)->next;
    }
    image = *slot;
    *slot = NULL;
    while (image) {
        struct Gm206MipImage* next = image->next;
        freeMipImage(card, image);
        image = next;
    }
}

// Called with engine_lock held. Images are private to a binding. No packet
// submitted before allocation can access the new storage.
static uint64_t pendingImageTicket(struct Gm206Binding* binding, const struct Gm206MipImage* image)
{
    const struct AsyncRing* ring = &binding->card->async;
    if (!ring->count || binding->issued == image->created || binding->issued == binding->retired) {
        return 0;
    }

    uint64_t ticket = binding->tickets[(binding->issued - 1) % ASYNC_SLOTS];
    return ticket > ring->completed ? ticket : 0;
}

static void retireRtgImage(struct Gm206Binding* binding, struct Gm206MipImage* image)
{
    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;

    ObtainSemaphore(&card->engine_lock);
    image->after = pendingImageTicket(binding, image);
    if (image->after) {
        image->next = binding->retiredImages;
        binding->retiredImages = image;
        image = NULL;
    }
    ReleaseSemaphore(&card->engine_lock);

    if (image) {
        freeMipImage(card, image);
    }
}

static LONG queryBinding(struct Gm206Binding* binding, RTG3DFence fence, BOOL wait)
{
    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;
    if (wait) {
        ObtainSemaphore(&card->engine_lock);
    } else if (!AttemptSemaphore(&card->engine_lock)) {
        return RTG3D_BUSY;
    }

    LONG result = RTG3D_INVALID;
    if (fence && fence <= binding->issued) {
        if (wait && fence > binding->retired) {
            waitAsync(card, binding->tickets[(fence - 1) % ASYNC_SLOTS]);
        }
        reapBinding(binding);
        result = fence <= binding->retired ? RTG3D_OK : card->async.failed ? RTG3D_DEVICE_LOST : RTG3D_BUSY;
    }
    ReleaseSemaphore(&card->engine_lock);
    return result;
}

static LONG pollBinding(APTR context, RTG3DFence fence)
{
    struct Gm206Binding* binding = context;
    LONG result = queryBinding(binding, fence, FALSE);
    RTG3DFence pinned = binding->pinned;
    return result == RTG3D_OK && pinned && fence >= pinned ? RTG3D_BUSY : result;
}

static LONG waitBinding(APTR context, RTG3DFence fence)
{
    struct Gm206Binding* binding = context;
    LONG result = queryBinding(binding, fence, TRUE);
    RTG3DFence pinned = binding->pinned;
    if (pinned && fence >= pinned) {
        struct ExecBase* SysBase = binding->card->exec;
        ObtainSemaphore(&binding->bitmapPin);
        ReleaseSemaphore(&binding->bitmapPin);
    }
    reapRtgImages(binding, FALSE);
    return result;
}

static void disposeBinding(struct Gm206Binding* binding)
{
    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;
    struct Library* P96Base = binding->p96;
    if (binding->unsafeBitmap) {
        p96UnlockBitMap(binding->unsafeBitmap, binding->unsafeLock);
    }
    if (binding->unsafeReadback) {
        card->board->FreeCardMem(card->board, binding->unsafeReadback);
    }

    releaseRtgObjects(binding);
    if (binding->depthStorage) {
        card->board->FreeCardMem(card->board, binding->depthStorage);
    }
    if (binding->inputStorage) {
        card->board->FreeCardMem(card->board, binding->inputStorage);
    }
    card->board->FreeCardMem(card->board, binding->storage);
    CloseLibrary(binding->p96);
    FreeVec(binding);
}

static void releaseDeferredBindings(struct Gm206Card* card)
{
    while (card->deferred_bindings) {
        struct Gm206Binding* binding = card->deferred_bindings;
        card->deferred_bindings = binding->deferred;
        disposeBinding(binding);
    }
}

static VOID closeBinding(APTR context)
{
    struct Gm206Binding* binding = context;
    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;
    LONG status = RTG3D_OK;
    if (binding->issued) {
        status = waitBinding(binding, binding->issued);
    }

    // Shutdown uses the existing worker semaphore and therefore works even
    // if Exec cannot allocate another signal or reply port for the caller.
    struct PresentRequest stop = {.message.mn_Length = sizeof(stop), .type = PRESENT_STOP};
    PutMsg(binding->presentPort, &stop.message);
    ObtainSemaphore(&binding->workerLifetime);
    ReleaseSemaphore(&binding->workerLifetime);

#ifdef RTG3D_LOOKUP_PROFILE
    saveLookupProfile(card, &binding->lookup_profile);
#endif
    saveUploadProfile(binding);
#ifdef RTG3D_COMPILER_WORKER
    stopRtgCompiler(SysBase, &binding->compiler);
#endif

    ObtainSemaphore(&card->engine_lock);
    BOOL safe = status == RTG3D_OK || !card->async.count;
    if (!safe) {
        binding->deferred = card->deferred_bindings;
        card->deferred_bindings = binding;
    }
    ReleaseSemaphore(&card->engine_lock);
    if (safe) {
        disposeBinding(binding);
    }
}

static LONG capsBinding(APTR context, struct RTG3DCaps* caps)
{
    if (!caps || caps->size < sizeof(*caps)) {
        return RTG3D_INVALID;
    }

    static const struct RTG3DCaps available = {.size = sizeof(*caps),
        .features = RTG3D_CAP_DEPTH_STENCIL | RTG3D_CAP_DEPTH_BIAS |
            RTG3D_CAP_DRAWABLE_READBACK | RTG3D_CAP_IMAGE_TARGET | RTG3D_CAP_CUBE_MAP |
            RTG3D_CAP_S3TC | RTG3D_CAP_DEPTH16_IMAGE | RTG3D_CAP_DRAWABLE_MSAA4,
        .maxImageWidth = 2048, .maxImageHeight = 4096, .maxVertexAttributes = 16,
        .maxTextureUnits = 16, .maxColorAttachments = 1};
    *caps = available;

    struct Gm206Binding* binding = context;
    if (binding->shaderValidation == SHADER_UNCHECKED) {
        // Earlier compiler builds link pairs but do not validate a lone stage.
        static const char probe[] = "#version 100\nvoid main() { gl_Position = vec4(0.0); }\n";
        const struct RTG3DShaderSource source = {RTG3D_VERTEX_SHADER, sizeof(probe) - 1, probe};
        LONG status = validateSharedGlsl(binding->card, &binding->compiler, &binding->work.shader,
            &source, 100, NULL, 0);
        binding->shaderValidation = status == RTG3D_OK ? SHADER_AVAILABLE : SHADER_UNAVAILABLE;
    }
    if (binding->shaderValidation == SHADER_AVAILABLE) {
        caps->features |= RTG3D_CAP_SHADER_VALIDATION;
    }
    return RTG3D_OK;
}

// Allocate only when a clear or draw uses the default depth/stencil buffer.
static BOOL bindRtgDepth(struct Gm206Binding* binding, struct Gm206GrState* state)
{
    if (!binding->depthStorage) {
        uint64_t bytes;
        unsigned scale = binding->msaa4 ? 2 : 1;
        binding->depthStorage = allocateBindingPlane(binding->card, binding->drawable.width * scale,
            binding->drawable.height * scale, 4, &binding->depthPitch, &binding->depthAddress, &bytes);
        if (!binding->depthStorage) {
            return FALSE;
        }
    }

    state->depth = GM206_Z24S8_VA + binding->depthAddress;
    state->depth_pitch = binding->depthPitch;
    state->depth_bits = 24;
    return TRUE;
}

static LONG beginBindingPacket(struct Gm206Binding* binding, unsigned* slot, struct Gm206DrawBatch* packet)
{
    struct Gm206Card* card = binding->card;
    reapBinding(binding);
    if (!card->gr_ready || card->async.failed || binding->issued == ~0UL) {
        return RTG3D_DEVICE_LOST;
    }

    struct NvidiaBatchFence next;
    LONG result = selectAsyncSlot(card, &next, slot);
    if (result != NVIDIA_QUEUE_ACCEPTED) {
        return result == NVIDIA_QUEUE_BUSY ? RTG3D_BUSY : RTG3D_DEVICE_LOST;
    }

    reapBinding(binding);
    if (binding->issued - binding->retired == ASYNC_SLOTS) {
        return RTG3D_BUSY;
    }

    struct Gm206Queue* queue = &card->gr_queue;
    *packet = (struct Gm206DrawBatch){.words = card->batch_words, .capacity = GM206_GR_DMA_PUSH_WORDS,
        .fence = queue->fence_va + asyncFenceOffset(*slot), .sequence = nextGm206Sequence(queue)};
    return RTG3D_OK;
}

static LONG acceptBindingPacket(struct Gm206Binding* binding, LONG status, const struct NvidiaBatchFence* native,
    RTG3DFence* fence)
{
    if (status == GM206_PACKET_TOO_LARGE) {
        return RTG3D_UNSUPPORTED;
    }
    if (status != NVIDIA_QUEUE_ACCEPTED) {
        return RTG3D_DEVICE_LOST;
    }

    binding->tickets[binding->issued % ASYNC_SLOTS] = (uint64_t)native->high << 32 | native->low;
    *fence = ++binding->issued;
    return RTG3D_OK;
}

static LONG publishBindingPacket(struct Gm206Binding* binding, unsigned slot, const struct Gm206DrawBatch* packet,
    ULONG dmaBytes, RTG3DFence* fence)
{
    struct NvidiaBatchFence native;
    LONG status = publishAsyncPacket(binding->card, slot, packet, dmaBytes, &native);
    return acceptBindingPacket(binding, status, &native, fence);
}

static BOOL validRect(const struct RTG3DRect* rect, ULONG width, ULONG height)
{
    return rect->x >= 0 && rect->y >= 0 && (ULONG)rect->x < width && (ULONG)rect->y < height &&
        rect->width && rect->height && rect->width <= width - rect->x && rect->height <= height - rect->y;
}

enum { CLEAR_COLOR = 0x4000, CLEAR_DEPTH = 0x0100, CLEAR_STENCIL = 0x0400 };

static BOOL appendRtgClear(struct Gm206DrawBatch* packet, const struct Gm206Surface* drawable,
    const struct RTG3DClear* clear, struct Gm206GrState* state, BOOL image)
{
    const struct RTG3DRect* r = &clear->rect;
    struct Gm206Rect rect = {r->x, image ? r->y : drawable->height - r->y - (LONG)r->height,
        r->width, r->height};
    uint32_t color[4];
    for (unsigned j = 0; j < 4; ++j) {
        color[j] = floatBits(clear->color[j]);
    }

    state->channels = clear->mask & CLEAR_COLOR ? clear->colorWriteMask : 0;
    state->clear_depth = (clear->mask & CLEAR_DEPTH) != 0;
    state->depth_value = floatBits(clear->depth);
    state->clear_stencil = (clear->mask & CLEAR_STENCIL) != 0;
    state->stencil_value = clear->stencil & 255;
    state->stencil[0].write_mask = clear->stencilWriteMask & 255;
    return appendGm206Clear(packet, drawable, rect, state, color);
}

static BOOL appendRtgImageBarrier(struct Gm206DrawBatch* packet)
{
    // NVB197 WAIT_FOR_IDLE and ROP_MINI_CACHE make prior writes visible
    // before texture invalidation in a later draw in the same packet.
    if (packet->used > packet->capacity || packet->capacity - packet->used < 4) {
        return FALSE;
    }

    packet->words[packet->used++] = 0x20010044;
    packet->words[packet->used++] = 0;
    // GM206 rejects a nonzero payload for FLUSH_AND_INVALIDATE_ROP_MINI_CACHE.
    packet->words[packet->used++] = 0x200100b5;
    packet->words[packet->used++] = 0;
    return TRUE;
}

static void bindDepthImage(struct Gm206GrState* state, const struct Gm206Surface* plane)
{
    state->depth = plane->address;
    state->depth_pitch = plane->pitch;
    state->depth_bits = 16;
}

static LONG appendRtgTargetClear(struct Gm206Binding* binding, struct Gm206DrawBatch* packet,
    const struct RTG3DClear* clear, struct Gm206GrState* state, BOOL before, struct Gm206RtgResource** image)
{
    *image = NULL;
    if (!clear->target) {
        return appendRtgClear(packet, &binding->drawable, clear, state, FALSE) ? RTG3D_OK : RTG3D_UNSUPPORTED;
    }

    struct Gm206Surface plane;
    LONG status = prepareRtgTarget(binding, clear->target, &plane, image, FALSE);
    if (status != RTG3D_OK) {
        return status;
    }

    struct Gm206GrState imageState = {0};
    if (plane.format == GM206_Z16_UNORM) {
        bindDepthImage(&imageState, &plane);
    }
    if (*image && before && !appendRtgImageBarrier(packet)) {
        return RTG3D_UNSUPPORTED;
    }
    return appendRtgClear(packet, &plane, clear, *image ? &imageState : state, *image != NULL) ?
        RTG3D_OK : RTG3D_UNSUPPORTED;
}

static LONG submitBinding(APTR context, const struct RTG3DCommand* commands, ULONG count, RTG3DFence* fence)
{
    struct Gm206Binding* binding = context;
    const struct Gm206Surface* drawable = &binding->drawable;
    if (!commands || !count || !fence) {
        return RTG3D_INVALID;
    }
    BOOL depth = FALSE, draws = FALSE, namedClear = FALSE;
    for (unsigned i = 0; i < count; ++i) {
        if (commands[i].size < sizeof(*commands)) {
            return RTG3D_UNSUPPORTED;
        }
        if (commands[i].kind == RTG3D_DRAW) {
            const struct RTG3DDraw* draw = &commands[i].data.draw;
            if (draw->count > VERTEX_BYTES / 2) {
                return RTG3D_INVALID;
            }
            if (draw->target) {
                struct Gm206Surface plane;
                struct Gm206RtgResource* image;
                LONG status = prepareRtgTarget(binding, draw->target, &plane, &image, TRUE);
                if (status != RTG3D_OK) {
                    return status;
                }
            }
            draws = TRUE;
            continue;
        }
        if (commands[i].kind != RTG3D_CLEAR) {
            return RTG3D_UNSUPPORTED;
        }

        const struct RTG3DClear* clear = &commands[i].data.clear;
        if (!clear->mask || (clear->mask & ~(CLEAR_COLOR | CLEAR_DEPTH | CLEAR_STENCIL)) ||
            clear->colorWriteMask > 15) {
            return RTG3D_INVALID;
        }

        struct Gm206Surface plane;
        const struct Gm206Surface* surface = drawable;
        if (clear->target) {
            struct Gm206RtgResource* image;
            LONG status = prepareRtgTarget(binding, clear->target, &plane, &image, TRUE);
            if (status != RTG3D_OK) {
                return status;
            }
            if (image && clear->mask != (plane.format == GM206_Z16_UNORM ? CLEAR_DEPTH : CLEAR_COLOR)) {
                return RTG3D_UNSUPPORTED;
            }
            namedClear |= image != NULL;
            surface = &plane;
        }
        if (!validRect(&clear->rect, surface->width, surface->height)) {
            return RTG3D_INVALID;
        }
        if (surface == drawable) {
            depth |= (clear->mask & (CLEAR_DEPTH | CLEAR_STENCIL)) != 0;
        }
    }
    if (draws) {
        return submitRtgDraws(binding, commands, count, fence, depth);
    }

    struct Gm206GrState state = {.msaa4 = binding->msaa4};
    if (depth && !bindRtgDepth(binding, &state)) {
        return RTG3D_NO_MEMORY;
    }

    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;
    struct Gm206DrawBatch packet;
    unsigned slot;
    ObtainSemaphore(&card->engine_lock);
    LONG result = beginBindingPacket(binding, &slot, &packet);
    if (result == RTG3D_OK) {
        for (unsigned i = 0; i < count && result == RTG3D_OK; ++i) {
            struct Gm206RtgResource* image;
            result = appendRtgTargetClear(binding, &packet, &commands[i].data.clear, &state, i != 0, &image);
        }
        if (result == RTG3D_OK) {
            result = finishQueuedGm206DrawBatch(&packet) ? publishBindingPacket(binding, slot, &packet, 0, fence) :
                RTG3D_UNSUPPORTED;
            if (result == RTG3D_OK && namedClear) {
                for (ULONG i = 0; i < count; ++i) {
                    const struct RTG3DClear* clear = &commands[i].data.clear;
                    if (clear->target && clear->target->depthStencil) {
                        recordRtgTargetWrite(findRtgResource(binding, clear->target->depthStencil));
                    } else if (clear->target && clear->target->colorCount && clear->colorWriteMask) {
                        recordRtgTargetWrite(findRtgResource(binding, clear->target->colors[0]));
                    }
                }
            }
        }
    }
    ReleaseSemaphore(&card->engine_lock);
    reapRtgImages(binding, FALSE);
    return result;
}

static LONG queueDrawableStore(struct Gm206Binding* binding, const struct RTG3DPresentInfo* info,
    const struct Gm206Surface* dest, const struct Gm206Surface* source, RTG3DFence* fence)
{
    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;
    struct Gm206DrawBatch packet;
    unsigned slot;

    ObtainSemaphore(&card->engine_lock);
    waitCopyEngine(card);
    LONG result = info->after <= binding->issued ? beginBindingPacket(binding, &slot, &packet) : RTG3D_INVALID;
    if (result == RTG3D_OK) {
        const struct RTG3DRect* r = &info->sourceRect;
        const struct Gm206Rect rect = {r->x, r->y, r->width, r->height};
        const struct Gm206Queue* queue = &card->gr_queue;
        uint32_t stride = ASYNC_SLOTS * 16;
        uint32_t offset = asyncFenceOffset(slot);

        if (binding->msaa4 && source == &binding->drawable) {
            packet.used = encodeGm206Resolve4(dest, source, rect, info->destX, info->destY,
                packet.fence, packet.sequence, packet.words, packet.capacity);
        } else {
            packet.used = encodeGm206QueuedStoreRect(dest, source, rect, info->destX, info->destY,
                packet.fence + stride, packet.fence + 2 * stride, packet.fence, packet.sequence,
                packet.words, packet.capacity);
            if (packet.used) {
                writeVram(card, queue->fence + offset + stride, 0);
                writeVram(card, queue->fence + offset + 2 * stride, 0);
            }
        }
        if (packet.used) {
            result = publishBindingPacket(binding, slot, &packet, 0, fence);
            if (result == RTG3D_OK) {
                card->async.p96_ticket = card->async.issued;
                card->async.p96_pending = TRUE;
            }
        } else {
            result = RTG3D_INVALID;
        }
    }
    ReleaseSemaphore(&card->engine_lock);
    return result;
}

static LONG lockPresent(struct Gm206Binding* binding, const struct RTG3DPresentInfo* info,
    RTG3DFence* fence, LONG* bitmapLock)
{
    struct Gm206Card* card = binding->card;
    struct Library* P96Base = binding->p96;
    struct RenderInfo surface;
    LONG lock = p96LockBitMap(info->bitmap, (UBYTE*)&surface, sizeof(surface));
    if (!lock) {
        return RTG3D_INVALID;
    }

    ULONG width = p96GetBitMapAttr(info->bitmap, P96BMA_WIDTH);
    ULONG height = p96GetBitMapAttr(info->bitmap, P96BMA_HEIGHT);
    ULONG base = p96GetBitMapAttr(info->bitmap, P96BMA_BOARDMEMBASE);
    struct RTG3DRect dest = {info->destX, info->destY, info->sourceRect.width, info->sourceRect.height};
    struct Gm206Surface linear;
    LONG result = RTG3D_INVALID;
    if (base == (ULONG)card->board->MemoryBase && width <= UINT16_MAX && height <= INT16_MAX &&
        validRect(&dest, width, height) && drawingSurface(card, &surface, surface.RGBFormat, 0, height, &linear) &&
        width <= linear.width && (uint64_t)linear.pitch * height <= linear.bytes) {
        linear.width = width;
        linear.bytes = (uint64_t)linear.pitch * height;
        result = queueDrawableStore(binding, info, &linear, &binding->drawable, fence);
        if (result == RTG3D_OK) {
            *bitmapLock = lock;
            return result;
        }
    }
    p96UnlockBitMap(info->bitmap, lock);
    return result;
}

static struct PresentRequest* nextPresentRequest(struct ExecBase* SysBase, struct MsgPort* port)
{
    WaitPort(port);
    return (APTR)GetMsg(port);
}

static void finishPresent(struct Gm206Binding* binding, struct BitMap* bitmap,
    LONG lock, RTG3DFence fence, struct timerequest* timer)
{
    struct Library* P96Base = binding->p96;
    struct ExecBase* SysBase = binding->card->exec;
    if (timer) {
        // Sleep without holding the graphics semaphore. The pin belongs to
        // this process until the GPU reports that it no longer writes it.
        timer->tr_node.io_Command = TR_ADDREQUEST;
        for (unsigned i = 0; i < 1000 && queryBinding(binding, fence, FALSE) == RTG3D_BUSY; ++i) {
            timer->tr_time.tv_secs = 0;
            timer->tr_time.tv_micro = 100;
            DoIO(&timer->tr_node);
        }
    }

    // A real fault uses the existing queue drain/abort path before release.
    LONG status = queryBinding(binding, fence, TRUE);
    ObtainSemaphore(&binding->card->engine_lock);
    BOOL safe = status == RTG3D_OK || !binding->card->async.count;
    if (!safe) {
        binding->unsafeBitmap = bitmap;
        binding->unsafeLock = lock;
    }
    ReleaseSemaphore(&binding->card->engine_lock);
    if (safe) {
        p96UnlockBitMap(bitmap, lock);
    }
    binding->pinned = 0;
    ReleaseSemaphore(&binding->bitmapPin);
}

static void runPresentWorker(void)
{
    struct ExecBase* SysBase = *(struct ExecBase**)4;
    struct Process* process = (APTR)FindTask(NULL);
    struct PresentRequest* start = nextPresentRequest(SysBase, &process->pr_MsgPort);
    struct MsgPort* port = CreateMsgPort();
    if (!port) {
        start->status = RTG3D_NO_MEMORY;
        Forbid();
        ReplyMsg(&start->message);
        return;
    }

    struct MsgPort* timerPort = CreateMsgPort();
    struct timerequest* timer = timerPort ? (APTR)CreateIORequest(timerPort, sizeof(*timer)) : NULL;
    BOOL timerOpen = timer && !OpenDevice(TIMERNAME, UNIT_MICROHZ, &timer->tr_node, 0);
    struct Gm206Binding* binding = start->binding;
    ObtainSemaphore(&binding->workerLifetime);
    binding->presentPort = port;
    start->status = RTG3D_OK;
    ReplyMsg(&start->message);

    struct PresentRequest* request;

    while ((request = nextPresentRequest(SysBase, port))->type != PRESENT_STOP) {
        struct BitMap* bitmap = request->info.bitmap;
        LONG lock = 0;
        RTG3DFence fence = 0;
        LONG status = lockPresent(binding, &request->info, &fence, &lock);
        if (status == RTG3D_OK) {
            ObtainSemaphore(&binding->bitmapPin);
            binding->pinned = fence;
        }
        request->fence = fence;
        request->status = status;
        ReplyMsg(&request->message);

        if (lock) {
            finishPresent(binding, bitmap, lock, fence, timerOpen ? timer : NULL);
        }
    }

    if (timerOpen) {
        CloseDevice(&timer->tr_node);
    }
    if (timer) {
        DeleteIORequest(&timer->tr_node);
    }
    if (timerPort) {
        DeleteMsgPort(timerPort);
    }
    DeleteMsgPort(port);
    Forbid();
    ReleaseSemaphore(&binding->workerLifetime);
}

static LONG presentBinding(APTR context, const struct RTG3DPresentInfo* info, RTG3DFence* fence)
{
    struct Gm206Binding* binding = context;
    if (!info || info->size < sizeof(*info) || !info->bitmap || !fence || info->source ||
        !validRect(&info->sourceRect, binding->drawable.width, binding->drawable.height) ||
        info->destX < 0 || info->destY < 0) {
        return RTG3D_INVALID;
    }

    struct PresentRequest request = {.type = PRESENT_COPY, .info = *info};
    LONG result = presentRequest(binding, &request);
    if (result == RTG3D_OK) {
        *fence = request.fence;
    }
    return result;
}

static LONG validateBindingShader(APTR context, const struct RTG3DShaderSource* source, ULONG version,
    char* log, ULONG logSize)
{
    struct Gm206Binding* binding = context;
    return validateSharedGlsl(binding->card, &binding->compiler, &binding->work.shader,
        source, version, log, logSize);
}

static const struct RTG3DShaderOperations gm206ProviderOps = {
    {sizeof(gm206ProviderOps), RTG3D_ABI_VERSION, openBinding, closeBinding, capsBinding,
        createRtgResource, destroyRtgResource, uploadRtgResource, readRtgResource,
        createRtgProgram, destroyRtgProgram, reflectRtgProgram, submitBinding, pollBinding, waitBinding, presentBinding},
    validateBindingShader
};

static CONST_STRPTR registerGm206Provider(struct Gm206Card* card)
{
    struct BoardInfo* board = card->board;
    if (!card->gr_ready) {
        if (!card->gr_config_valid) {
            return (CONST_STRPTR)"display-only (VBIOS graphics configuration unavailable)";
        }
        if (!card->acr_size.vram) {
            return (CONST_STRPTR)"display-only (graphics firmware unavailable at startup)";
        }
        if (!card->acr_range.size) {
            return (CONST_STRPTR)"display-only (firmware VRAM reservation failed)";
        }
        if (!card->gr_range.size) {
            return (CONST_STRPTR)"display-only (graphics context preparation failed)";
        }
        return (CONST_STRPTR)"display-only (graphics engine unavailable)";
    }
    if (!card->ce_ready) {
        return (CONST_STRPTR)"display-only (copy engine unavailable)";
    }
    if (!board->AllocCardMem || !board->FreeCardMem) {
        return (CONST_STRPTR)"display-only (P96 memory callbacks unavailable)";
    }

    struct ExecBase* SysBase = card->exec;
    struct Library* RTG3DBase = OpenLibrary("rtg3d.library", 1);
    if (!RTG3DBase) {
        return (CONST_STRPTR)"display-only (cannot open rtg3d.library at startup)";
    }

    card->provider = (struct RTG3DProvider){sizeof(card->provider), RTG3D_ABI_VERSION,
        (CONST_STRPTR)"nvidia.card", board->MemoryBase, card, &gm206ProviderOps.base, board->BoardNum};
    LONG result = RTG3DRegisterProvider(&card->provider);
    if (result == RTG3D_OK) {
        card->registry = RTG3DBase;
        return (CONST_STRPTR)"registered";
    }

    CloseLibrary(RTG3DBase);
    if (result == RTG3D_NO_MEMORY) {
        return (CONST_STRPTR)"display-only (RTG3D registration out of memory)";
    }
    return (CONST_STRPTR)"display-only (RTG3D registration rejected)";
}
/* SPDX-License-Identifier: MPL-2.0 */

#include "attribute_map.h"
#include "uniform_layout.h"

struct Gm206RtgProgram {
    struct Gm206RtgProgram* next;
    RTG3DHandle handle;
    UBYTE* binary;
    struct NvidiaProgram program;
    struct NvidiaProgramHandle* native;
    struct Gm206UniformMap* uniformMap;
    uint8_t slots[RTG_ATTRIBUTE_COUNT];
    ULONG uniforms[];
};

struct Gm206RtgStream {
    struct Gm206RtgStream* next;
    struct NvidiaVertexStream* native;
    uint64_t after;
};

struct Gm206IndexBounds {
    const UBYTE* values;
    ULONG count, width, lowest, highest;
};

struct Gm206RtgResource {
    struct Gm206RtgResource* next;
    RTG3DHandle handle;
    struct Gm206MipImage* image;
    struct Gm206RtgStream* stream;
    ULONG byteSize;
    ULONG stagedVertexBytes;
    BOOL gpuOwnsLevelZero;
    union {
        ULONG levels[sizeof(((struct Gm206MipLayout*)0)->levels) / sizeof(struct Gm206MipLevel)];
        struct Gm206IndexBounds indexBounds;
    };
    UBYTE bytes[];
};

static struct Gm206RtgProgram* findRtgProgram(struct Gm206Binding* binding, RTG3DHandle handle)
{
    for (struct Gm206RtgProgram* program = binding->programs; program; program = program->next) {
        if (program->handle == handle) {
            return program;
        }
    }
    return NULL;
}

#ifdef RTG3D_RESOURCE_CACHE
static struct Gm206RtgResource** resourceCacheSlot(struct Gm206Binding* binding, RTG3DHandle handle)
{
    return &binding->resource_cache[handle & (RESOURCE_CACHE_SIZE - 1)];
}
#endif

static struct Gm206RtgResource* findRtgResource(struct Gm206Binding* binding, RTG3DHandle handle)
{
#ifdef RTG3D_LOOKUP_PROFILE
    ++binding->lookup_profile.requests;
#endif
#ifdef RTG3D_RESOURCE_CACHE
    struct Gm206RtgResource** slot = resourceCacheSlot(binding, handle);
    if (*slot && (*slot)->handle == handle) {
#ifdef RTG3D_LOOKUP_PROFILE
        ++binding->lookup_profile.hits;
#endif
        return *slot;
    }
#endif

    for (struct Gm206RtgResource* object = binding->resources; object; object = object->next) {
#ifdef RTG3D_LOOKUP_PROFILE
        ++binding->lookup_profile.visited;
#endif
        if (object->handle == handle) {
#ifdef RTG3D_RESOURCE_CACHE
            *slot = object;
#endif
            return object;
        }
    }
    return NULL;
}

static LONG createRtgProgram(APTR context, const struct RTG3DProgramInfo* info, RTG3DHandle* handle)
{
    struct Gm206Binding* binding = context;
    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;
    if (!handle) {
        return RTG3D_INVALID;
    }
    if (binding->nextHandle == ~0UL) {
        return RTG3D_NO_MEMORY;
    }

    UBYTE* binary = NULL;
    ULONG bytes = 0;
    struct CachedShader* pending = NULL;
    LONG status = compileSharedGlsl(card, &binding->compiler, &binding->work.shader, info,
        &binary, &bytes, &pending);
    if (status != RTG3D_OK) {
        return status;
    }

    struct NvidiaProgram decoded;
    uint8_t slots[RTG_ATTRIBUTE_COUNT];
    if (!readNvidiaProgram(binary, bytes, &decoded) || !mapRtgAttributes(&decoded, slots)) {
        FreeVec(pending);
        FreeVec(binary);
        return RTG3D_INVALID;
    }

    struct Gm206RtgProgram* program = AllocVec(sizeof(*program) +
        decoded.vertex.uniform_bytes + decoded.fragment.uniform_bytes, MEMF_PUBLIC);
    struct NvidiaProgramHandle* native = program ? createProgramOnCard(card, binary, bytes) : NULL;
    if (!native) {
        FreeVec(pending);
        if (program) {
            FreeVec(program);
        }
        FreeVec(binary);
        return card->gr_ready ? RTG3D_NO_MEMORY : RTG3D_DEVICE_LOST;
    }

    rememberShader(card, pending, binary, bytes);
    *program = (struct Gm206RtgProgram){
        .next = binding->programs, .handle = ++binding->nextHandle, .binary = binary, .program = decoded, .native = native,
    };
    uint32_t first;
    uint32_t count = measureUniformMap(&decoded, &first);
    if (count) {
        struct Gm206UniformMap* map = AllocVec(sizeof(*map) + count * sizeof(map->entries[0]),
            MEMF_PUBLIC | MEMF_CLEAR);
        if (map) {
            map->first = first;
            map->count = count;
            populateUniformMap(&decoded, map);
            program->uniformMap = map;
        }
    }

    CopyMem(slots, program->slots, sizeof(slots));
    binding->programs = program;
    *handle = program->handle;
    return RTG3D_OK;
}

static void reapRtgStreams(struct Gm206Binding* binding, BOOL drain)
{
    if (!binding->retiredStreams) {
        return;
    }

    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;
    struct Gm206RtgStream* ready = NULL;
    ObtainSemaphore(&card->engine_lock);
    if (drain && !card->async.failed) {
        waitAsync(card, card->async.issued);
    }
    reapAsync(card);

    struct Gm206RtgStream** entry = &binding->retiredStreams;
    while (*entry) {
        struct Gm206RtgStream* stream = *entry;
        if (stream->after > card->async.completed && card->async.count) {
            entry = &stream->next;
            continue;
        }
        *entry = stream->next;
        stream->native = unlinkVertexStream(card, stream->native);
        stream->next = ready;
        ready = stream;
    }
    ReleaseSemaphore(&card->engine_lock);

    while (ready) {
        struct Gm206RtgStream* stream = ready;
        ready = stream->next;
        if (stream->native) {
            card->board->FreeCardMem(card->board, stream->native->storage);
            FreeVec(stream->native);
        }
        FreeVec(stream);
    }
}

static void retireRtgStream(struct Gm206Binding* binding, struct Gm206RtgResource* resource)
{
    resource->stagedVertexBytes = 0;
    struct Gm206RtgStream* stream = resource->stream;
    if (!stream) {
        return;
    }

    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;
    ObtainSemaphore(&card->engine_lock);
    stream->after = card->async.issued;
    ReleaseSemaphore(&card->engine_lock);
    stream->next = binding->retiredStreams;
    binding->retiredStreams = stream;
    resource->stream = NULL;
    reapRtgStreams(binding, FALSE);
}

static VOID destroyRtgProgram(APTR context, RTG3DHandle handle)
{
    struct Gm206Binding* binding = context;
    struct ExecBase* SysBase = binding->card->exec;
    struct Gm206RtgProgram** entry = &binding->programs;
    while (*entry && (*entry)->handle != handle) {
        entry = &(*entry)->next;
    }
    if (*entry) {
        struct Gm206RtgProgram* program = *entry;
        *entry = program->next;
        deleteProgramOnCard(binding->card, program->native);
        if (program->uniformMap) {
            FreeVec(program->uniformMap);
        }
        FreeVec(program->binary);
        FreeVec(program);
    }
}

static LONG reflectRtgProgram(APTR context, RTG3DHandle handle, ULONG interface, ULONG index,
    char* name, ULONG length, struct RTG3DReflection* reflection)
{
    struct Gm206Binding* binding = context;
    struct Gm206RtgProgram* program = findRtgProgram(binding, handle);
    if (!program || !name || !reflection || reflection->size < sizeof(*reflection)) {
        return RTG3D_INVALID;
    }
    if (interface != RTG3D_ATTRIB && interface != RTG3D_UNIFORM) {
        return RTG3D_UNSUPPORTED;
    }

    for (ULONG i = 0; i < program->program.symbol_count; ++i) {
        struct NvidiaProgramSymbol symbol;
        if (!getNvidiaProgramSymbol(&program->program, i, &symbol)) {
            return RTG3D_INVALID;
        }
        if ((symbol.kind == NVIDIA_ATTRIBUTE) != (interface == RTG3D_ATTRIB) || index--) {
            continue;
        }

        ULONG bytes = 1;
        while (symbol.name[bytes - 1]) {
            ++bytes;
        }
        if (bytes > length) {
            return RTG3D_NO_MEMORY;
        }
        struct ExecBase* SysBase = binding->card->exec;
        CopyMem((APTR)symbol.name, name, bytes);
        *reflection = (struct RTG3DReflection){sizeof(*reflection), symbol.location, symbol.type, symbol.array_size};
        return RTG3D_OK;
    }
    return RTG3D_INVALID;
}

static struct Gm206MipImage* createRtgImage(struct Gm206Binding* binding, unsigned format,
    UWORD width, UWORD height, UWORD levels, ULONG alignment, unsigned faces)
{
    struct Gm206MipImage* image = createAlignedMipImage(binding->card, format, width, height, levels,
        alignment, faces);
    if (!image && binding->retiredImages) {
        reapRtgImages(binding, TRUE);
        image = createAlignedMipImage(binding->card, format, width, height, levels, alignment, faces);
    }
    if (image) {
        image->created = binding->issued;
    }
    return image;
}

static APTR allocateRtgStage(struct Gm206Binding* binding, ULONG bytes, uint32_t* address)
{
    APTR storage = allocateProgramMemory(binding->card, bytes, address);
    if (!storage && binding->retiredImages) {
        reapRtgImages(binding, TRUE);
        storage = allocateProgramMemory(binding->card, bytes, address);
    }
    return storage;
}

static BOOL uploadRtgLevel(struct Gm206Binding* binding, struct Gm206MipImage* image,
    unsigned face, unsigned level, const void* stage, ULONG pitch)
{
    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;

    ObtainSemaphore(&card->engine_lock);
    waitCopyEngine(card);

    // The copy still completes before the staging surface can be freed.
    // Only an overwrite can require an earlier graphics packet to finish.
    uint64_t ticket = pendingImageTicket(binding, image);
    BOOL ok = !card->async.failed && !card->async.lost &&
        (!ticket || waitAsync(card, ticket) == NVIDIA_FENCE_COMPLETE) &&
        uploadMipLevel(card, image, face, level, stage, pitch);
    ReleaseSemaphore(&card->engine_lock);
    return ok;
}

static LONG createRtgResource(APTR context, const struct RTG3DResourceInfo* info, RTG3DHandle* handle)
{
    struct Gm206Binding* binding = context;
    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;
    if (!info || info->size < sizeof(*info) || !handle) {
        return RTG3D_INVALID;
    }
    if (binding->nextHandle == ~0UL) {
        return RTG3D_NO_MEMORY;
    }

    ULONG bytes = info->byteSize;
    struct Gm206MipLayout layout = {0};
    unsigned faces = info->kind == RTG3D_CUBE_MAP ? 6 : 1;
    if (info->kind == RTG3D_IMAGE || info->kind == RTG3D_CUBE_MAP) {
        if (faces == 6 && info->width != info->height) {
            return RTG3D_INVALID;
        }
        if (info->format == GM206_DEPTH16) {
            if (faces != 1 || info->levels != 1) {
                return RTG3D_UNSUPPORTED;
            }
        } else if (info->format != GM206_RGBA8 && (info->format < GM206_DXT1_RGB || info->format > GM206_DXT5_RGBA)) {
            return RTG3D_UNSUPPORTED;
        }
        if (!layoutGm206MipChain(info->format, info->width, info->height, info->levels, &layout)) {
            return RTG3D_INVALID;
        }
        if ((uint64_t)layout.bytes * faces + 511 > card->board->MemorySize) {
            return RTG3D_NO_MEMORY;
        }
        bytes = 0;
        for (unsigned i = 0; i < layout.count; ++i) {
            bytes += layout.levels[i].row_bytes * layout.levels[i].rows * faces;
        }
    } else if (info->kind != RTG3D_BUFFER) {
        return RTG3D_UNSUPPORTED;
    }
    if (bytes > INT32_MAX - sizeof(struct Gm206RtgResource)) {
        return RTG3D_NO_MEMORY;
    }

    struct Gm206RtgResource* resource = AllocVec(sizeof(*resource) + bytes, MEMF_PUBLIC | MEMF_CLEAR);
    if (!resource) {
        return RTG3D_NO_MEMORY;
    }
    if (layout.count) {
        resource->image = createRtgImage(binding, info->format, info->width, info->height,
            info->levels, info->format == GM206_DEPTH16 ? 4096 : 512, faces);
        if (!resource->image) {
            FreeVec(resource);
            return RTG3D_NO_MEMORY;
        }

        if (info->format == GM206_DEPTH16 && info->size >= sizeof(struct RTG3DDepthImageInfo)) {
            const struct RTG3DDepthImageInfo* depth = (const struct RTG3DDepthImageInfo*)info;
            resource->image->depthRedOnly = depth->redOnly;
        }

        ULONG offset = 0;
        for (unsigned i = 0; i < layout.count; ++i) {
            resource->levels[i] = offset;
            offset += layout.levels[i].row_bytes * layout.levels[i].rows;
        }
    }

    resource->byteSize = bytes;
    resource->handle = ++binding->nextHandle;
    resource->next = binding->resources;
    binding->resources = resource;
    *handle = resource->handle;
    return RTG3D_OK;
}

static VOID destroyRtgResource(APTR context, RTG3DHandle handle)
{
    struct Gm206Binding* binding = context;
    struct ExecBase* SysBase = binding->card->exec;
    struct Gm206RtgResource** entry = &binding->resources;
    while (*entry && (*entry)->handle != handle) {
        entry = &(*entry)->next;
    }
    if (*entry) {
        struct Gm206RtgResource* resource = *entry;
        *entry = resource->next;
#ifdef RTG3D_RESOURCE_CACHE
        struct Gm206RtgResource** slot = resourceCacheSlot(binding, handle);
        if (*slot == resource) {
            *slot = NULL;
        }
#endif
        if (resource->image) {
            retireRtgImage(binding, resource->image);
        }
        retireRtgStream(binding, resource);
        FreeVec(resource);
    }
}

static void describeRtgImage(const struct Gm206MipImage* image, struct Gm206Surface* surface)
{
    const struct Gm206MipLevel* mip = &image->layout.levels[0];
    *surface = (struct Gm206Surface){.address = mipAddress(image),
        .bytes = image->layout.bytes, .pitch = mip->pitch, .width = mip->width, .height = mip->height,
        .format = image->layout.format == GM206_DEPTH16 ? GM206_Z16_UNORM : GM206_A8B8G8R8};
}

static LONG alignRtgImageForDrawing(struct Gm206Binding* binding, struct Gm206RtgResource* resource)
{
    struct Gm206Card* card = binding->card;
    struct Gm206MipImage* old = resource->image;
    const struct Gm206MipLevel* mip = &old->layout.levels[0];
    struct Gm206MipImage* image = createRtgImage(binding, GM206_RGBA8, mip->width, mip->height, 1, 4096, 1);
    if (!image) {
        return RTG3D_NO_MEMORY;
    }

    LONG status = RTG3D_OK;
    if (old->uploaded[0] & 1) {
        struct ExecBase* SysBase = card->exec;
        uint32_t address;
        ULONG pitch = mip->width * 4;
        ULONG size = pitch * mip->rows;
        APTR storage = allocateRtgStage(binding, size, &address);
        if (!storage) {
            freeMipImage(card, image);
            return RTG3D_NO_MEMORY;
        }

        UBYTE* stage = card->bar1 + address;
        CopyMem(resource->bytes, stage, size);
        BOOL uploaded = uploadRtgLevel(binding, image, 0, 0, stage, pitch);
        card->board->FreeCardMem(card->board, storage);
        if (!uploaded) {
            status = RTG3D_DEVICE_LOST;
        }
    }

    if (status == RTG3D_OK) {
        resource->image = image;
        retireRtgImage(binding, old);
    } else {
        freeMipImage(card, image);
    }
    return status;
}

static LONG prepareRtgTarget(struct Gm206Binding* binding, const struct RTG3DTarget* target,
    struct Gm206Surface* surface, struct Gm206RtgResource** image, BOOL prepare)
{
    *image = NULL;
    if (!target || (!target->colorCount && !target->depthStencil)) {
        *surface = binding->drawable;
        return RTG3D_OK;
    }
    BOOL depth = target->depthStencil != 0;
    if (depth ? target->colorCount != 0 : target->colorCount != 1 || !target->colors) {
        return RTG3D_UNSUPPORTED;
    }

    RTG3DHandle handle = depth ? target->depthStencil : target->colors[0];
    struct Gm206RtgResource* resource = findRtgResource(binding, handle);
    if (!resource || !resource->image) {
        return RTG3D_INVALID;
    }
    const struct Gm206MipLevel* mip = &resource->image->layout.levels[0];
    if (resource->image->faces != 1 || resource->image->layout.count != 1 ||
        resource->image->layout.format != (depth ? GM206_DEPTH16 : GM206_RGBA8) || mip->width > 2048 || mip->height > 4096) {
        return RTG3D_UNSUPPORTED;
    }
    if (resource->image->address & 4095) {
        LONG status = prepare ? alignRtgImageForDrawing(binding, resource) : RTG3D_UNSUPPORTED;
        if (status != RTG3D_OK) {
            return status;
        }
    }

    describeRtgImage(resource->image, surface);
    *image = resource;
    return RTG3D_OK;
}

static void recordRtgTargetWrite(struct Gm206RtgResource* resource)
{
    resource->gpuOwnsLevelZero = TRUE;
    resource->image->uploaded[0] |= 1;
}

static LONG readRtgPlane(struct Gm206Binding* binding, const struct Gm206Surface* surface,
    const struct RTG3DTransfer* transfer, BOOL image);

static void transferRows(struct ExecBase* SysBase, const UBYTE* source, UBYTE* dest,
    ULONG sourcePitch, ULONG destPitch, ULONG bytes, ULONG rows)
{
    for (ULONG y = 0; y < rows; ++y) {
        CopyMem((APTR)(source + y * sourcePitch), dest + y * destPitch, bytes);
    }
}

// Convert 68k depth words to little-endian Z16 without reading back from the PCI aperture.
static void packDepth16(const struct RTG3DTransfer* transfer, UBYTE* dest, ULONG pitch)
{
    for (ULONG y = 0; y < transfer->height; ++y, dest += pitch) {
        const UBYTE* source = (const UBYTE*)transfer->data + y * transfer->rowBytes;
        for (ULONG x = 0; x < transfer->width; ++x) {
            dest[2 * x] = source[4 * x + 3];
            dest[2 * x + 1] = source[4 * x + 2];
        }
    }
}

// Keep the texture allocator's register frame off the buffer transfer path.
static __attribute__((noinline)) LONG transferRtgImage(struct Gm206Binding* binding, struct Gm206RtgResource* resource,
    const struct RTG3DTransfer* transfer, BOOL upload)
{
    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;
    struct Gm206MipImage* image = resource->image;
    if (transfer->offset >= image->faces || transfer->level >= image->layout.count) {
        return RTG3D_INVALID;
    }

    const struct Gm206MipLevel* mip = &image->layout.levels[transfer->level];
    BOOL depth = image->layout.format == GM206_DEPTH16;
    BOOL compressed = image->layout.format >= GM206_DXT1_RGB;
    BOOL whole = transfer->width == mip->width && transfer->height == mip->height;
    if (!transfer->data || !transfer->width || !transfer->height || ((compressed || depth) && !whole) ||
        transfer->x >= mip->width || transfer->width > mip->width - transfer->x ||
        transfer->y >= mip->height || transfer->height > mip->height - transfer->y) {
        return RTG3D_INVALID;
    }

    ULONG pitch = mip->row_bytes;
    ULONG rows = compressed ? mip->rows : transfer->height;
    ULONG bytes = compressed ? pitch : transfer->width * 4;
    if (transfer->rowBytes < bytes || transfer->byteCount < bytes ||
        rows - 1 > (transfer->byteCount - bytes) / transfer->rowBytes) {
        return RTG3D_INVALID;
    }

    ULONG offset = transfer->y * pitch + transfer->x * 4;
    ULONG size = pitch * mip->rows;
    UBYTE* shadow = resource->bytes + resource->levels[transfer->level];
    if (transfer->offset) {
        shadow += transfer->offset * (resource->byteSize / image->faces);
    }
    if (!upload) {
        if (resource->gpuOwnsLevelZero) {
            struct Gm206Surface surface;
            describeRtgImage(image, &surface);
            return readRtgPlane(binding, &surface, transfer, TRUE);
        }
        if (depth) {
            for (ULONG y = 0; y < rows; ++y) {
                const UBYTE* source = shadow + y * pitch;
                UBYTE* dest = (UBYTE*)transfer->data + y * transfer->rowBytes;
                for (ULONG x = 0; x < mip->width; ++x) {
                    dest[4 * x] = dest[4 * x + 1] = 0;
                    dest[4 * x + 2] = source[2 * x + 1];
                    dest[4 * x + 3] = source[2 * x];
                }
            }
        } else {
            transferRows(SysBase, shadow + offset, transfer->data, pitch, transfer->rowBytes, bytes, rows);
        }
        return RTG3D_OK;
    }

    if (!whole && resource->gpuOwnsLevelZero) {
        struct Gm206Surface surface;
        describeRtgImage(image, &surface);
        const struct RTG3DTransfer previous = {.size = sizeof(previous), .width = mip->width,
            .height = mip->height, .rowBytes = pitch, .byteCount = size, .data = shadow};
        LONG status = readRtgPlane(binding, &surface, &previous, TRUE);
        if (status != RTG3D_OK) {
            return status;
        }
    }

    uint32_t address;
    APTR storage = allocateRtgStage(binding, size, &address);
    if (!storage) {
        return RTG3D_NO_MEMORY;
    }

    UBYTE* stage = card->bar1 + address;
    if (!whole) {
        CopyMem(shadow, stage, size);
    }
    if (depth) {
        packDepth16(transfer, stage, pitch);
    } else {
        transferRows(SysBase, transfer->data, stage + offset, transfer->rowBytes, pitch, bytes, rows);
    }

    BOOL ok = uploadRtgLevel(binding, image, transfer->offset, transfer->level, stage, pitch);
    card->board->FreeCardMem(card->board, storage);
    if (!ok) {
        return RTG3D_DEVICE_LOST;
    }

    if (depth) {
        packDepth16(transfer, shadow, pitch);
    } else {
        transferRows(SysBase, transfer->data, shadow + offset, transfer->rowBytes, pitch, bytes, rows);
    }
    resource->gpuOwnsLevelZero = FALSE;
    return RTG3D_OK;
}

static LONG transferRtgResource(APTR context, const struct RTG3DTransfer* transfer, BOOL upload)
{
    struct Gm206Binding* binding = context;
    if (!transfer || transfer->size < sizeof(*transfer) || (!transfer->data && transfer->byteCount)) {
        return RTG3D_INVALID;
    }

    struct Gm206RtgResource* resource = findRtgResource(binding, transfer->resource);
    if (!resource) {
        return RTG3D_INVALID;
    }
    if (resource->image) {
        return transferRtgImage(binding, resource, transfer, upload);
    }

    if (transfer->offset > resource->byteSize || transfer->byteCount > resource->byteSize - transfer->offset) {
        return RTG3D_INVALID;
    }
    if (!transfer->byteCount) {
        return RTG3D_OK;
    }

    if (upload) {
        resource->indexBounds.values = NULL;
        resource->stagedVertexBytes = 0;
        if (resource->stream) {
            retireRtgStream(binding, resource);
        }
    }

    struct ExecBase* SysBase = binding->card->exec;
    UBYTE* bytes = resource->bytes + transfer->offset;
    CopyMem(upload ? transfer->data : bytes, upload ? bytes : transfer->data, transfer->byteCount);
    return RTG3D_OK;
}

static LONG uploadRtgResource(APTR context, const struct RTG3DTransfer* transfer)
{
    return transferRtgResource(context, transfer, TRUE);
}

static LONG readRtgPlane(struct Gm206Binding* binding, const struct Gm206Surface* drawable,
    const struct RTG3DTransfer* transfer, BOOL image)
{
    const struct RTG3DRect rect = {transfer->x, transfer->y, transfer->width, transfer->height};
    if (!transfer->data || transfer->offset || transfer->level ||
        !validRect(&rect, drawable->width, drawable->height)) {
        return RTG3D_INVALID;
    }

    ULONG rowBytes = rect.width * 4;
    if (transfer->rowBytes < rowBytes || transfer->byteCount < rowBytes ||
        rect.height - 1 > (transfer->byteCount - rowBytes) / transfer->rowBytes) {
        return RTG3D_INVALID;
    }

    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;
    if (binding->unsafeReadback || card->async.failed) {
        return RTG3D_DEVICE_LOST;
    }

    unsigned cpp = drawable->format == GM206_R5G6B5 || drawable->format == GM206_Z16_UNORM ? 2 : 4;
    struct Gm206Surface linear = {.width = rect.width, .height = rect.height, .format = drawable->format};
    // The 902D resolve needs a 128-byte destination pitch, including for
    // single-pixel reads. Keep the requested width for clipping and transfer.
    unsigned storageWidth = rect.width;
    if (binding->msaa4 && !image) {
        storageWidth = ((storageWidth * cpp + 127) & ~127u) / cpp;
    }
    APTR storage = allocateBindingPlane(card, storageWidth, rect.height, cpp,
        &linear.pitch, &linear.address, &linear.bytes);
    if (!storage) {
        return RTG3D_NO_MEMORY;
    }

    const struct RTG3DPresentInfo copy = {.size = sizeof(copy),
        .sourceRect = {rect.x, image ? rect.y : drawable->height - rect.y - (LONG)rect.height, rect.width, rect.height},
        .after = binding->issued};
    RTG3DFence fence;
    LONG result = queueDrawableStore(binding, &copy, &linear, drawable, &fence);
    if (result == RTG3D_BUSY) {
        lockSynchronous(card);
        ReleaseSemaphore(&card->engine_lock);
        result = queueDrawableStore(binding, &copy, &linear, drawable, &fence);
    }
    if (result == RTG3D_OK) {
        result = waitBinding(binding, fence);
    }
    if (result == RTG3D_OK) {
        const volatile UBYTE* start = card->bar1 + linear.address;
        for (ULONG row = 0; row < rect.height; ++row) {
            ULONG sourceRow = image ? row : rect.height - 1 - row;
            const volatile UBYTE* source = start + sourceRow * linear.pitch;
            UBYTE* output = (UBYTE*)transfer->data + row * transfer->rowBytes;

            for (ULONG col = 0; col < rect.width; ++col, source += cpp, output += 4) {
                if (cpp == 4) {
                    output[0] = source[image ? 0 : 2];
                    output[1] = source[1];
                    output[2] = source[image ? 2 : 0];
                    output[3] = source[3];
                } else if (drawable->format == GM206_Z16_UNORM) {
                    output[0] = output[1] = 0;
                    output[2] = source[1];
                    output[3] = source[0];
                } else {
                    unsigned pixel = (unsigned)source[1] << 8 | source[0];
                    unsigned red = (pixel >> 11) & 31;
                    unsigned green = (pixel >> 5) & 63;
                    unsigned blue = pixel & 31;
                    output[0] = (red << 3) | (red >> 2);
                    output[1] = (green << 2) | (green >> 4);
                    output[2] = (blue << 3) | (blue >> 2);
                    output[3] = 255;
                }
            }
        }
    }

    // Keep an unresolved readback pinned through the same deferred teardown
    // as a bitmap with a pending presentation.
    ObtainSemaphore(&card->engine_lock);
    BOOL safe = result != RTG3D_DEVICE_LOST || !card->async.count;
    if (!safe) {
        binding->unsafeReadback = storage;
    }
    ReleaseSemaphore(&card->engine_lock);
    if (safe) {
        card->board->FreeCardMem(card->board, storage);
    }
    return result;
}

static LONG readRtgResource(APTR context, const struct RTG3DTransfer* transfer)
{
    if (transfer && transfer->size >= sizeof(*transfer) && transfer->resource == RTG3D_DEFAULT_DRAWABLE) {
        struct Gm206Binding* binding = context;
        return readRtgPlane(binding, &binding->drawable, transfer, FALSE);
    }
    return transferRtgResource(context, transfer, FALSE);
}

static void releaseRtgObjects(struct Gm206Binding* binding)
{
    while (binding->resources) {
        destroyRtgResource(binding, binding->resources->handle);
    }
    while (binding->programs) {
        destroyRtgProgram(binding, binding->programs->handle);
    }
    reapRtgImages(binding, TRUE);
    reapRtgStreams(binding, TRUE);
}
/* SPDX-License-Identifier: MPL-2.0 */

void configureRtgViewport(const struct RTG3DRasterState* state, ULONG height, BOOL image, FLOAT* scale, FLOAT* translate);

static inline __attribute__((always_inline)) void copyUniformVectors(struct ExecBase* SysBase,
    ULONG* dest, const UBYTE* source, ULONG vectors, unsigned components)
{
    switch (components) {
        case 4:
            CopyMem((APTR)source, dest, vectors * 16);
            break;
        case 3:
            for (ULONG i = 0; i < vectors; ++i, dest += 4, source += 12) {
                __builtin_memcpy(dest, source, 12);
            }
            break;
        case 2:
            for (ULONG i = 0; i < vectors; ++i, dest += 4, source += 8) {
                __builtin_memcpy(dest, source, 8);
            }
            break;
        case 1:
            for (ULONG i = 0; i < vectors; ++i, dest += 4, source += 4) {
                __builtin_memcpy(dest, source, 4);
            }
            break;
    }
}

static BOOL packRtgUniforms(struct Gm206Binding* binding, struct Gm206RtgProgram* program,
    const struct RTG3DBindings* bindings, struct Gm206RtgDraw* prepared,
    struct Gm206RtgResource* const* written, ULONG writtenCount)
{
    prepared->pendingImageWrites = 0;
    prepared->needsTextureBarrier = FALSE;
    struct ExecBase* SysBase = binding->card->exec;
    ULONG vertexBytes = program->program.vertex.uniform_bytes;
    ULONG fragmentBytes = program->program.fragment.uniform_bytes;
    ULONG* stage[2] = {program->uniforms, program->uniforms + vertexBytes / 4};
    for (ULONG i = 0; i < (vertexBytes + fragmentBytes) / 4; ++i) {
        program->uniforms[i] = 0;
    }

    UBYTE samplerUnits[2][16] = {{0}};
    for (ULONG i = 0; i < bindings->uniformCount; ++i) {
        const struct RTG3DUniform* uniform = &bindings->uniforms[i];
        if (uniform->location < 0 || !uniform->values) {
            return FALSE;
        }

        struct Gm206UniformLayout fallback;
        const struct Gm206UniformLayout* layout = lookupUniformLayout(&program->program, program->uniformMap,
            uniform->location, &fallback);
        if (!layout || !uniformUploadFits(layout, uniform->elements, uniform->byteCount)) {
            return FALSE;
        }

        const UBYTE* source = uniform->values;
        unsigned components = layout->components;
        for (unsigned s = 0; s < 2; ++s) {
            ULONG offset = layout->offset[s];
            if (offset == UINT32_MAX) {
                continue;
            }
            if (layout->sampler) {
                for (ULONG e = 0; e < uniform->elements; ++e) {
                    ULONG unit;
                    __builtin_memcpy(&unit, source + 4 * e, 4);
                    if (unit >= 16) {
                        return FALSE;
                    }
                    samplerUnits[s][offset + e] = unit;
                }
            } else {
                ULONG* dest = stage[s] + offset;
                ULONG vectors = uniform->elements * layout->columns;
                copyUniformVectors(SysBase, dest, source, vectors, components);
            }
        }
    }

    prepared->draw.vertex_uniforms = stage[0];
    prepared->draw.fragment_uniforms = stage[1];
    prepared->draw.vertex_uniform_bytes = vertexBytes;
    prepared->draw.fragment_uniform_bytes = fragmentBytes;
    unsigned counts[2] = {program->native->sampler_count[0], program->native->sampler_count[1]};
    if (!counts[0] && !counts[1]) {
        return TRUE;
    }

    const struct RTG3DTextureBinding* units[16] = {0};
    for (ULONG i = 0; i < bindings->textureCount; ++i) {
        const struct RTG3DTextureBinding* sampler = &bindings->textures[i];
        if (sampler->unit >= 16 || units[sampler->unit] || sampler->wrapS > UINT16_MAX ||
            sampler->wrapT > UINT16_MAX || sampler->minFilter > UINT16_MAX || sampler->magFilter > UINT16_MAX) {
            return FALSE;
        }
        units[sampler->unit] = sampler;
    }

    for (unsigned s = 0; s < 2; ++s) {
        for (unsigned i = 0; i < counts[s]; ++i) {
            const struct RTG3DTextureBinding* sampler = units[samplerUnits[s][i]];
            struct Gm206RtgResource* resource = sampler ? findRtgResource(binding, sampler->image) : NULL;
            if (!resource || !resource->image || resource == prepared->targetImage) {
                return FALSE;
            }

            ULONG slot = 0;
            while (slot < writtenCount && written[slot] != resource) {
                ++slot;
            }
            BOOL queuedWrite = slot != writtenCount;
            prepared->needsTextureBarrier |= queuedWrite || resource->gpuOwnsLevelZero;
            const struct Gm206MipImage* image = resource->image;
            BOOL cube = (program->native->cube_slots[s] & (1u << i)) != 0;
            if (cube != (image->faces == 6)) {
                return FALSE;
            }
            if (!(image->uploaded[0] & 1)) {
                if (!queuedWrite) {
                    return FALSE;
                }
                prepared->pendingImageWrites |= 1UL << (16 * s + i);
            }

            prepared->images[s][i] = image;
            prepared->textures[s][i] = (struct NvidiaSampler2D){image->view.rgba, image->view.pitch,
                image->layout.levels[0].width, image->layout.levels[0].height,
                sampler->wrapS, sampler->wrapT, sampler->minFilter, sampler->magFilter};
        }
    }
    prepared->samplers = (struct NvidiaProgramSamplers){prepared->textures[0], prepared->textures[1], counts[0], counts[1]};
    prepared->command.samplers = &prepared->samplers;
    return TRUE;
}

static LONG decodeRtgIndices(struct Gm206Binding* binding, const struct RTG3DDraw* draw,
    struct Gm206RtgDraw* prepared, ULONG* first)
{
    *first = draw->first;
    prepared->draw.vertices = draw->count;
    prepared->indices.values = NULL;
    if (!draw->indexBuffer) {
        return draw->baseVertex || draw->first > INT32_MAX ? RTG3D_INVALID : RTG3D_OK;
    }

    struct Gm206RtgResource* resource = findRtgResource(binding, draw->indexBuffer);
    unsigned bytes = draw->indexType == 0x1401 ? 1 : draw->indexType == 0x1403 ? 2 : draw->indexType == 0x1405 ? 4 : 0;
    if (!resource || resource->image || !bytes || draw->indexOffset > resource->byteSize ||
        draw->count > (resource->byteSize - draw->indexOffset) / bytes) {
        return RTG3D_INVALID;
    }

    ULONG lowest = UINT32_MAX;
    ULONG highest = 0;
    const UBYTE* values = resource->bytes + draw->indexOffset;
    // A buffer owns its bytes until the next upload. Cache only the raw
    // extrema so each draw still validates its own signed base vertex.
    struct Gm206IndexBounds* bounds = &resource->indexBounds;
    if (bounds->values == values && bounds->count == draw->count && bounds->width == bytes) {
        lowest = bounds->lowest;
        highest = bounds->highest;
    } else {
        if (bytes == 2 && !((uintptr_t)values & 1)) {
            const AlignedIndexWord* input = (const AlignedIndexWord*)values;
            for (ULONG i = 0; i < draw->count; ++i) {
                ULONG index = input[i];
                if (index < lowest) {
                    lowest = index;
                }
                if (index > highest) {
                    highest = index;
                }
            }
        } else {
            const UBYTE* address = values;
            for (ULONG i = 0; i < draw->count; ++i, address += bytes) {
                ULONG index = indexValue(address, bytes);
                if (index < lowest) {
                    lowest = index;
                }
                if (index > highest) {
                    highest = index;
                }
            }
        }

        *bounds = (struct Gm206IndexBounds){values, draw->count, bytes, lowest, highest};
    }

    // The base applies uniformly, so the two extrema validate the whole range.
    int64_t firstVertex = (int64_t)lowest + draw->baseVertex;
    if (firstVertex < 0 || (int64_t)highest + draw->baseVertex > INT32_MAX) {
        return RTG3D_INVALID;
    }
    if (highest - lowest > UINT16_MAX) {
        return RTG3D_UNSUPPORTED;
    }

    prepared->indices = (struct Gm206IndexSource){.values = values, .lowest = lowest, .width = bytes};
    prepared->draw.vertices = highest - lowest + 1;
    prepared->command.index_count = draw->count;
    *first = firstVertex;
    return RTG3D_OK;
}

static void prepareResidentStream(struct Gm206Binding* binding, struct Gm206RtgResource* resource)
{
    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;
    struct Gm206RtgStream* stream = AllocVec(sizeof(*stream), MEMF_PUBLIC);
    if (stream) {
        stream->native = createVertexStreamOnCard(card, (const FLOAT*)resource->bytes, resource->byteSize / 16);
        if (stream->native) {
            resource->stream = stream;
        } else {
            FreeVec(stream);
        }
    }
}

static BOOL shouldPromoteStream(struct Gm206RtgResource* resource, ULONG stagedBytes)
{
    // Both paths byte-swap the source. Avoid converting the whole buffer
    // until its generation has saved that much repeated staging.
    if (stagedBytes >= resource->byteSize - resource->stagedVertexBytes) {
        resource->stagedVertexBytes = 0;
        return TRUE;
    }

    resource->stagedVertexBytes += stagedBytes;
    return FALSE;
}

static BOOL vertexLayout(const struct RTG3DVertexAttrib* attr, unsigned width, struct Gm206VertexLayout* layout)
{
    // Maxwell B197 component-width and numeric-type fields. Normalized
    // integer arrays are converted by the GPU's fetch unit.
    static const UBYTE widths[3][4] = {
        {0x1d, 0x18, 0x13, 0x0a},
        {0x1b, 0x0f, 0x05, 0x03},
        {0x12, 0x04, 0x02, 0x01},
    };
    unsigned row, numeric, one;
    switch (attr->type) {
        case 0x1400:  // GL_BYTE
        case 0x1402:  // GL_SHORT
            row = (attr->type - 0x1400) / 2;
            numeric = attr->normalized ? 1 : 6;
            one = attr->normalized ? (1u << ((8u << row) - 1)) - 1 : 1;
            break;
        case 0x1401:  // GL_UNSIGNED_BYTE
        case 0x1403:  // GL_UNSIGNED_SHORT
            row = (attr->type - 0x1401) / 2;
            numeric = attr->normalized ? 2 : 5;
            one = attr->normalized ? (1u << (8u << row)) - 1 : 1;
            break;
        case 0x1406:  // GL_FLOAT
            row = 2;
            numeric = 7;
            one = 0x3f800000;
            break;
        default:
            return FALSE;
    }

    layout->supplied = attr->components < width ? attr->components : width;
    layout->fetched = attr->type == 0x1406 ? layout->supplied : width;
    layout->format = (numeric << 27) | ((uint32_t)widths[row][layout->fetched - 1] << 21);
    layout->one = one;
    layout->component_bytes = 1u << row;
    return TRUE;
}

static LONG prepareRtgVertices(struct Gm206Binding* binding, const struct Gm206RtgProgram* program,
    const struct RTG3DBindings* bindings, struct Gm206RtgDraw* prepared, ULONG first, BOOL mayAllocate)
{
    unsigned locations = 0, supplied = 0;
    for (ULONG i = 0; i < bindings->attribCount; ++i) {
        const struct RTG3DVertexAttrib* attr = &bindings->attribs[i];
        if (attr->location >= RTG_ATTRIBUTE_COUNT || (locations & (1u << attr->location))) {
            return RTG3D_INVALID;
        }
        locations |= 1u << attr->location;
        unsigned slot = program->slots[attr->location];
        if (slot == RTG_ATTRIBUTE_UNUSED) {
            continue;
        }
        unsigned width = program->native->attribute_words[slot];
        supplied |= 1u << slot;
        if (!width) {
            continue;
        }

        struct Gm206VertexLayout* layout = &prepared->layouts[slot];
        if (!attr->components || attr->components > 4 || !vertexLayout(attr, width, layout)) {
            return RTG3D_UNSUPPORTED;
        }
        struct Gm206RtgResource* resource = findRtgResource(binding, attr->buffer);
        // submitRtgDraw accepts one instance. A per-instance input therefore
        // fetches the first row for every vertex, regardless of vertex ID.
        ULONG stride = 0;
        if (!attr->divisor) {
            stride = attr->stride ? attr->stride : attr->components * layout->component_bytes;
        }
        uint64_t address = (uint64_t)first * stride + attr->offset;
        uint64_t end = address + ((uint64_t)prepared->draw.vertices - 1) * stride +
            layout->supplied * layout->component_bytes;
        if (!resource || resource->image || end < address || end > resource->byteSize) {
            return RTG3D_INVALID;
        }

        struct NvidiaVertexInput* input = &prepared->inputs[slot];
        if (attr->type == 0x1406 && layout->supplied == width && stride == 16 && !(address & 15) &&
            resource->byteSize / 16 >= (address / 16) + prepared->draw.vertices) {
            if (!resource->stream && mayAllocate &&
                shouldPromoteStream(resource, prepared->draw.vertices * width * 4)) {
                prepareResidentStream(binding, resource);
            }
            if (resource->stream) {
                *input = (struct NvidiaVertexInput){
                    .stream = resource->stream->native, .first = address / 16,
                };
                continue;
            }
        }
        *input = (struct NvidiaVertexInput){
            .data = (const FLOAT*)(resource->bytes + (ULONG)address), .stride = stride,
        };
    }

    for (unsigned i = 0; i < RTG_ATTRIBUTE_COUNT; ++i) {
        if (program->native->attribute_words[i]) {
            if (!(supplied & (1u << i))) {
                return RTG3D_UNSUPPORTED;
            }
            prepared->draw.slots = i + 1;
        }
    }
    return RTG3D_OK;
}

static unsigned clipCoordinate(int64_t value, unsigned limit)
{
    return value <= 0 ? 0 : (uint64_t)value >= limit ? limit : value;
}

static BOOL prepareRtgRaster(const struct RTG3DRasterState* raster, struct Gm206RtgDraw* prepared)
{
    if (!raster || raster->size < sizeof(*raster) || raster->colorWriteMask > 15 ||
        (raster->flags & ~(RTG3D_RASTER_SCISSOR | RTG3D_RASTER_CULL | RTG3D_RASTER_BLEND |
            RTG3D_RASTER_DEPTH_TEST | RTG3D_RASTER_DEPTH_WRITE | RTG3D_RASTER_STENCIL | RTG3D_RASTER_DEPTH_BIAS))) {
        return FALSE;
    }
    if ((raster->flags & RTG3D_RASTER_DEPTH_BIAS) && raster->size < sizeof(struct RTG3DDepthBiasRaster)) {
        return FALSE;
    }

    BOOL image = prepared->targetImage != NULL;
    BOOL depthOnly = prepared->plane->format == GM206_Z16_UNORM;
    if (depthOnly && (raster->flags & RTG3D_RASTER_STENCIL)) {
        return FALSE;
    }
    if (image && !depthOnly && (raster->flags & (RTG3D_RASTER_DEPTH_TEST | RTG3D_RASTER_DEPTH_WRITE | RTG3D_RASTER_STENCIL))) {
        return FALSE;
    }

    const struct RTG3DRect* viewport = &raster->viewport;
    const struct RTG3DRect* scissor = &raster->scissor;
    const struct Gm206Surface* drawable = prepared->plane;
    unsigned left = 0, right = drawable->width, top = drawable->height, bottom = 0;
    if (raster->flags & RTG3D_RASTER_SCISSOR) {
        left = clipCoordinate(scissor->x, drawable->width);
        right = clipCoordinate((int64_t)scissor->x + scissor->width, drawable->width);
        bottom = clipCoordinate(scissor->y, drawable->height);
        top = clipCoordinate((int64_t)scissor->y + scissor->height, drawable->height);
    }
    if (right == left || top == bottom || !viewport->width || !viewport->height) {
        prepared->clip = (struct Gm206Rect){0};
        return TRUE;
    }

    prepared->clip = (struct Gm206Rect){left, image ? bottom : drawable->height - top, right - left, top - bottom};
    prepared->target = (struct G84RenderState){0};
    struct G84DrawTarget* target = &prepared->target.target;
    configureRtgViewport(raster, drawable->height, image, target->scale, target->translate);

    struct Gm206GrState* state = &prepared->raster;
    *state = (struct Gm206GrState){0};
    state->channels = depthOnly ? 0 : raster->colorWriteMask;
    if (raster->flags & RTG3D_RASTER_DEPTH_BIAS) {
        const struct RTG3DDepthBiasRaster* depth_bias = (const struct RTG3DDepthBiasRaster*)raster;
        state->polygon_offset = TRUE;
        state->offset_factor = floatBits(depth_bias->factor);
        state->offset_units = floatBits(depth_bias->units);
    }
    if (raster->flags & RTG3D_RASTER_DEPTH_TEST) {
        state->depth_func = raster->depthCompare;
        state->depth_write = (raster->flags & RTG3D_RASTER_DEPTH_WRITE) != 0;
    }
    if (raster->flags & RTG3D_RASTER_STENCIL) {
        const struct RTG3DStencilFace* faces[] = {&raster->frontStencil, &raster->backStencil};
        state->stencil_test = TRUE;
        for (unsigned i = 0; i < 2; ++i) {
            const struct RTG3DStencilFace* face = faces[i];
            state->stencil[i] = (struct Gm206StencilFace){
                .func = face->compare, .fail = face->fail, .zfail = face->depthFail, .zpass = face->pass,
                .ref = face->reference & 255, .read_mask = face->compareMask & 255, .write_mask = face->writeMask & 255,
            };
        }
    }
    state->blend = (raster->flags & RTG3D_RASTER_BLEND) != 0;
    state->src_rgb = raster->blendSrcRGB;
    state->dst_rgb = raster->blendDestRGB;
    state->src_alpha = raster->blendSrcAlpha;
    state->dst_alpha = raster->blendDestAlpha;
    state->equation_rgb = raster->blendEquationRGB;
    state->equation_alpha = raster->blendEquationAlpha;
    for (unsigned i = 0; i < 4; ++i) {
        state->blend_color[i] = floatBits(raster->blendColor[i]);
    }
    state->raster_face = TRUE;
    state->front_face = raster->frontFace ? raster->frontFace : 0x901;
    if (image) {
        state->front_face ^= 1;
    }
    state->cull_face = (raster->flags & RTG3D_RASTER_CULL) ? raster->cullFace : 0;
    return TRUE;
}

static LONG prepareRtgDraw(struct Gm206Binding* binding, const struct RTG3DDraw* draw,
    struct Gm206RtgDraw* prepared, BOOL mayAllocate,
    struct Gm206RtgResource* const* written, ULONG writtenCount)
{
    prepared->command.draw = NULL;
    const struct RTG3DBindings* bindings = draw->bindings;
    struct Gm206RtgProgram* program = findRtgProgram(binding, draw->program);
    if (!program || !bindings || bindings->size < sizeof(*bindings) || bindings->attribCount > 16 ||
        (bindings->attribCount && !bindings->attribs) || (bindings->uniformCount && !bindings->uniforms) ||
        (bindings->textureCount && !bindings->textures) || draw->count > VERTEX_BYTES / 2 || draw->primitive > 6) {
        return RTG3D_INVALID;
    }
    if (draw->instanceCount != 1 || bindings->storageCount) {
        return RTG3D_UNSUPPORTED;
    }

    prepared->plane = &binding->drawable;
    prepared->targetImage = NULL;
    if (draw->target) {
        LONG status = prepareRtgTarget(binding, draw->target, &prepared->imagePlane, &prepared->targetImage, FALSE);
        if (status != RTG3D_OK) {
            return status;
        }
        prepared->plane = &prepared->imagePlane;
    }

    if (!prepareRtgRaster(draw->raster, prepared)) {
        return RTG3D_UNSUPPORTED;
    }
    prepared->raster.msaa4 = binding->msaa4 && !prepared->targetImage;
    if (!draw->count || !prepared->clip.width || !prepared->clip.height) {
        return RTG3D_OK;
    }
    if (prepared->plane->format == GM206_Z16_UNORM) {
        bindDepthImage(&prepared->raster, prepared->plane);
    } else if (draw->raster->flags & (RTG3D_RASTER_DEPTH_TEST | RTG3D_RASTER_STENCIL)) {
        if (!binding->depthStorage && !mayAllocate) {
            return RTG3D_UNSUPPORTED;
        }
        if (!bindRtgDepth(binding, &prepared->raster)) {
            return RTG3D_NO_MEMORY;
        }
    }

    prepared->draw = (struct NvidiaProgramDraw){
        .state = &prepared->target, .program = program->native, .primitive = draw->primitive,
    };
    prepared->command = (struct NvidiaProgramBatchDraw){.draw = &prepared->draw};
    if (!packRtgUniforms(binding, program, bindings, prepared, written, writtenCount)) {
        return RTG3D_INVALID;
    }

    ULONG first;
    LONG status = decodeRtgIndices(binding, draw, prepared, &first);
    if (status == RTG3D_OK) {
        status = prepareRtgVertices(binding, program, bindings, prepared, first, mayAllocate);
    }
    if (status == RTG3D_OK) {
        prepared->command.vertex_id_base = first;
    }
    return status;
}

static LONG finishRtgDraws(struct Gm206Binding* binding, struct ProgramBatch* batch, unsigned slot, RTG3DFence* fence)
{
    for (unsigned i = 0; batch->bound_streams && batch->push.capacity - batch->push.used >= 2; ++i) {
        if (batch->bound_streams & (1u << i)) {
            batch->push.words[batch->push.used++] = 0x20010000u | ((0x1c00 + 16 * i) >> 2);
            batch->push.words[batch->push.used++] = 0;
            batch->bound_streams &= ~(1u << i);
        }
    }
    if (batch->bound_streams || !finishQueuedGm206DrawBatch(&batch->push)) {
        return RTG3D_UNSUPPORTED;
    }

    struct Gm206Card* card = binding->card;
    if (binding->inputStorage) {
        if (batch->used) {
            if (binding->uploadSlots) {
                struct NvidiaBatchFence native;
                LONG upload = publishUploadedPacket(card, slot, &batch->push, batch->used, batch->va,
                    &binding->inputStorage, binding->uploadSlots, binding->uploadFallback, &native);
                if (upload != GM206_UPLOAD_UNAVAILABLE) {
                    if (upload == NVIDIA_QUEUE_ACCEPTED) {
                        ++binding->uploaded;
                        card->gr_context.legacy_front_face = batch->push.legacy_front_face;
                    }
                    return acceptBindingPacket(binding, upload, &native, fence);
                }
            }

            // Reserve a separate bank from the draw and presentation fences.
            uint32_t offset = asyncFenceOffset(slot) + ASYNC_SLOTS * 4 * 16;
            uint64_t source = card->async.va + slot * card->async.slot_bytes;
            if (!encodeGm206InputUpload(source, batch->va, batch->used, card->gr_queue.fence_va + offset,
                    batch->push.sequence, batch->push.words, GM206_INPUT_UPLOAD_WORDS)) {
                return RTG3D_UNSUPPORTED;
            }
            writeVram(card, card->gr_queue.fence + offset, 0);
        } else {
            // Draws without bound inputs leave the reserved prefix unused.
            unsigned words = batch->push.used - GM206_INPUT_UPLOAD_WORDS;
            for (unsigned i = 0; i < words; ++i) {
                batch->push.words[i] = batch->push.words[i + GM206_INPUT_UPLOAD_WORDS];
            }
            batch->push.used = words;
        }
    }

    readVram(card, card->gr_queue.fence);
    LONG status = publishBindingPacket(binding, slot, &batch->push, batch->used, fence);
    if (status == RTG3D_OK) {
        if (binding->inputStorage && batch->used) {
            ++binding->inlineUploads;
        }
        card->gr_context.legacy_front_face = batch->push.legacy_front_face;
    }
    return status;
}

static LONG submitRtgDraws(struct Gm206Binding* binding, const struct RTG3DCommand* commands,
    ULONG count, RTG3DFence* fence, BOOL clearDepth)
{
    if (count > GM206_RTG_DRAW_BATCH_MAX) {
        return RTG3D_UNSUPPORTED;
    }

    struct Gm206GrState clearState = {.msaa4 = binding->msaa4};
    if (clearDepth && !bindRtgDepth(binding, &clearState)) {
        return RTG3D_NO_MEMORY;
    }

    struct Gm206Card* card = binding->card;
    struct ExecBase* SysBase = card->exec;
    struct ProgramBatch batch = {.bytes = card->async.slot_bytes};
    struct Gm206DrawTarget target = {0};
    struct Gm206RtgResource* written[GM206_RTG_DRAW_BATCH_MAX];
    ULONG writtenCount = 0;
    unsigned slot = 0;
    BOOL locked = FALSE;
    LONG status = RTG3D_OK;

    for (ULONG i = 0; i < count && status == RTG3D_OK; ++i) {
        struct Gm206RtgDraw* prepared = &binding->work.draw;
        BOOL clear = commands[i].kind == RTG3D_CLEAR;
        if (!clear) {
            // Allocations can reenter card drawing. After taking a staging slot
            // prepare the remaining draws without calling Picasso96 allocation.
            status = prepareRtgDraw(binding, &commands[i].data.draw, prepared, !locked,
                written, writtenCount);
            if (status != RTG3D_OK || !prepared->command.draw) {
                continue;
            }
        }

        if (!locked) {
            ObtainSemaphore(&card->engine_lock);
            locked = TRUE;
            waitCopyEngine(card);
            status = beginBindingPacket(binding, &slot, &batch.push);
            if (status != RTG3D_OK) {
                break;
            }

            batch.data = card->async.data + slot * card->async.slot_bytes;
            if (binding->inputStorage) {
                batch.va = binding->inputAddress + slot * card->async.slot_bytes;
                batch.push.used = GM206_INPUT_UPLOAD_WORDS;
            } else {
                batch.va = card->async.va + slot * card->async.slot_bytes;
            }
            batch.push.legacy_front_face = card->gr_context.legacy_front_face;
            if (count > 1) {
                // Only the commands in this packet share these DMA slices.
                batch.slices = &binding->stagedSlices;
                batch.slices->validVertices = 0;
                batch.slices->validIndices = FALSE;
                batch.push.target = &target;
            }
        }

        if (clear) {
            const struct RTG3DClear* command = &commands[i].data.clear;
            struct Gm206RtgResource* image;
            status = appendRtgTargetClear(binding, &batch.push, command, &clearState, i != 0, &image);
            if (status == RTG3D_OK && image && (command->colorWriteMask || (command->mask & CLEAR_DEPTH))) {
                written[writtenCount++] = image;
            }
            continue;
        }

        batch.member = &prepared->command;
        batch.inputs = prepared->inputs;
        batch.source_indices = prepared->indices.values ? &prepared->indices : NULL;
        batch.vertex_layouts = prepared->layouts;
        batch.mip_images = prepared->images;
        batch.pendingImageWrites = prepared->pendingImageWrites;
        if (((prepared->needsTextureBarrier || (prepared->targetImage && i)) && !appendRtgImageBarrier(&batch.push)) ||
            !appendProgram(card, &batch, prepared->plane, prepared->clip, &prepared->raster)) {
            status = RTG3D_UNSUPPORTED;
        } else if (prepared->targetImage && (prepared->raster.channels || prepared->raster.depth_write)) {
            written[writtenCount++] = prepared->targetImage;
        }
    }

    // Only publish after every draw has fit. A rejected batch cannot partially execute.
    if (status == RTG3D_OK) {
        if (locked) {
            status = finishRtgDraws(binding, &batch, slot, fence);
            if (status == RTG3D_OK) {
                for (ULONG i = 0; i < writtenCount; ++i) {
                    recordRtgTargetWrite(written[i]);
                }
            }
        } else {
            *fence = binding->issued;
        }
    }
    if (locked) {
        ReleaseSemaphore(&card->engine_lock);
    }
    reapRtgImages(binding, FALSE);
    reapRtgStreams(binding, FALSE);
    return status;
}

static uint32_t reportedVoltageFloor(const struct Gm206VoltageTable* table, uint32_t clock_uv, uint32_t state_uv)
{
    if (!table->mask || !clock_uv) {
        return 0;
    }

    uint32_t floor = gm206VoltageFloor(table, clock_uv, state_uv);
    return floor ? floor : UINT32_MAX;
}

LONG readGm206Status(struct List* boards, APTR device, struct NvidiaDisplayCheck* sample, BOOL check_lut)
{
    struct NvidiaStatus* status = &sample->status;

    // An initialized card stays resident while the caller has the library open.
    for (struct Node* node = boards->lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct Gm206Card* card = (APTR)node;

        if (!card->initialized || card->pci.board != device) {
            continue;
        }
        struct ExecBase* SysBase = card->exec;

        // A monitor refresh must never wait for the GPU or a hotplug operation.
        if (!AttemptSemaphore(&card->display_lock)) {
            return NV_BUSY;
        }
        if (!AttemptSemaphore(&card->engine_lock)) {
            ReleaseSemaphore(&card->display_lock);
            return NV_BUSY;
        }
        status->board = card->board->BoardNum;
        status->p96_bytes = card->board->MemorySize;
        status->vram_mib = card->vram_mib;
        status->active = card->output.attached && card->output.visible && card->selected;
        status->output = card->output.port.native_dp ? NV_DP : NV_TMDS;
        status->audio = card->output.audio.present;
        status->width = card->output.mode.width;
        status->height = card->output.mode.height;
        status->pixel_hz = card->output.mode.pixel_clock_hz;
        status->copy = card->ce_ready;
        status->fill = card->fill_ready;
        status->graphics = card->gr_ready;
        status->registry = card->registry != NULL;
        status->slots = card->async.data && !card->async.disabled ? ASYNC_SLOTS : 0;
        status->queued = card->async.count;
        status->submitted = (ULONG)card->async.issued;
        status->queue_error = card->async.failed || card->async.lost;
        if (check_lut) {
            CopyMem(&card->blits, &sample->blits, sizeof(sample->blits));
        }
        if (check_lut && card->async.failed) {
            CopyMem(&card->async.fault, &sample->fault, sizeof(sample->fault));
        }
        ReleaseSemaphore(&card->engine_lock);
        if (check_lut) {
            CopyMem(&card->link, &sample->link, sizeof(card->link));
            sample->initial_core_khz = card->initial_clocks.core_khz;
            sample->initial_memory_khz = card->initial_clocks.memory_khz;
            // GM206's VBIOS uses the doubled GPC clock domain.
            sample->rated_core_khz = card->limits.rated_gpc_limit * 500UL;
            sample->boost_core_khz = card->limits.boost_gpc_limit * 500UL;
            sample->rated_memory_khz = card->limits.rated_memory_mhz * 1000UL;
            sample->requested_uv = gm206RequestedVoltage(&card->output.display.registers, &card->voltage);
            struct Gm206VoltagePoints points = readGm206VoltagePoints(&card->output.display.registers,
                &card->voltage_map);
            sample->speedo = points.speedo;
            sample->rated_curve_uv = points.rated_uv;
            sample->boost_curve_uv = points.boost_uv;
            sample->lut_matches = checkGm206LinearLut(&card->output, sample->lut_rgb);
        }
        unsigned temperature = gm206TemperatureFixed(&card->output.display.registers);
        status->temperature = temperature >> 8;
        if (check_lut && sample->speedo) {
            sample->temperature_fixed = temperature;
            sample->state_curve_uv = gm206StateVoltage(&card->voltage_map, sample->speedo, temperature);
        }
        ReleaseSemaphore(&card->display_lock);

        if (check_lut && card->limits.rated_gpc_limit) {
            struct Gm206GpcLimits limits;
            struct Gm206GpcClock clock;
            if (readGm206GpcLimits(card->bios, card->directory.legacy_size, card->directory.pll_table, &limits) &&
                calculateGm206GpcClock(&card->output.display.registers, &limits, card->limits.rated_gpc_limit, &clock)) {
                sample->rated_pll_khz = clock.core_khz;
                sample->reference_khz = limits.reference_mhz * 1000UL;
                sample->pll_m = clock.m;
                sample->pll_n = clock.n;
                sample->pll_p = clock.p;
                sample->pll_sdm = clock.sdm;
            }
        }

        if (sample->state_curve_uv) {
            sample->voltage_ceiling_uv = gm206VoltageCeiling(&card->voltage_map, sample->speedo, temperature);
            sample->rated_floor_uv = reportedVoltageFloor(&card->voltage, sample->rated_curve_uv, sample->state_curve_uv);
            sample->boost_floor_uv = reportedVoltageFloor(&card->voltage, sample->boost_curve_uv, sample->state_curve_uv);
        }

        struct Gm206Clocks clocks = readGm206Clocks(&card->output.display.registers);
        status->core_khz = clocks.core_khz;
        status->memory_khz = clocks.memory_khz;
        return NV_READY;
    }
    return NV_OFFLINE;
}
