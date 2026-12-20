// SPDX-License-Identifier: MPL-2.0
#include "pci.h"
#include "gm206_gr_firmware.h"
#include <boardinfo.h>
#include <nvidia/draw.h>
#include <exec/memory.h>
#include <proto/rtg3d.h>
#include <devices/timer.h>
#include <dos/var.h>
#include <graphics/gfxbase.h>
#include <intuition/intuitionbase.h>
#include <libraries/gadtools.h>
#include <libraries/pcitags.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/gadtools.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/nvidia.h>
#include <proto/pcie.h>
#include <proto/Picasso96.h>
#include <stdio.h>
#include <string.h>

struct IntuitionBase* IntuitionBase;
struct GfxBase* GfxBase;
struct Library *GadToolsBase, *PCIEBase, *P96Base, *NvidiaBase;

static const char version[] __attribute__((used)) = VERSION_STRING;

enum { PCI, MEMORY, SENSORS, DISPLAY, ENGINES, QUEUE, GROUPS };
enum { BOARD = GROUPS, INTERVAL, SAVE, USE, EXPORT, QUIT };
enum { MAX_BOARDS = 16, HISTORY = 60, LINE = 96 };
static const char* const groups[] = {"PCIe", "VRAM", "Sensors", "Display", "2D / 3D", "Queue"};
static const char* const actions[] = {"Save", "Use", "Export Log", "Quit"};
static const char* const intervals[] = {"1 second", "2 seconds", "5 seconds", "Paused", NULL};
static const unsigned seconds[] = {1, 2, 5, 0};

struct Board {
    struct pci_dev* device;
    ULONG id, bus, slot, function;
    char name[44];
};

struct Sample {
    struct DateStamp time;
    char line[GROUPS][LINE];
    char bars[LINE];
    ULONG used, total, queued, slots;
};

struct Panel {
    struct Window* window;
    struct DrawInfo* draw;
    struct Gadget* gadgets;
    APTR visual;
    WORD x, y, width, row;
    struct Board boards[MAX_BOARDS];
    const char* names[MAX_BOARDS + 1];
    unsigned count, selected, interval, mask;
    struct Sample history[HISTORY];
    unsigned next, samples;
    const char* message;
};

static struct Panel panel;

static void enumerate(struct Panel* p)
{
    struct TagItem filter[] = {{PRM_Vendor, 0x10de}, {PRM_Class, 3}, {TAG_DONE, 0}};
    struct pci_dev* device = NULL;

    while (PCIEBase && p->count < MAX_BOARDS && (device = FindBoardA(device, filter))) {
        struct Board* board = &p->boards[p->count];
        struct TagItem tags[] = {{PRM_Device, (ULONG)&board->id}, {PRM_BusNumber, (ULONG)&board->bus},
            {PRM_SlotNumber, (ULONG)&board->slot}, {PRM_FunctionNumber, (ULONG)&board->function}, {TAG_DONE, 0}};

        if (GetBoardAttrsA(device, tags) != 4) {
            continue;
        }
        board->device = device;
        const char* model = board->id == 0x1401 ? "GTX 960" : board->id == 0x402 ? "8600 GT" : "NVIDIA";

        snprintf(board->name, sizeof(board->name), "%s   %lu:%lu.%lu", model, board->bus, board->slot, board->function);
        p->names[p->count++] = board->name;
    }
    if (!p->count) {
        p->names[0] = "No NVIDIA display";
    }
}

static void readPci(struct Sample* s, const struct Board* board)
{
    ULONG bar0 = 0, bar1 = 0, size = 0;
    struct TagItem tags[] = {{PRM_MemoryAddr0, (ULONG)&bar0}, {PRM_MemoryAddr1, (ULONG)&bar1},
        {PRM_MemorySize1, (ULONG)&size}, {TAG_DONE, 0}};
    struct NvidiaLink state = readNvidiaLink(PCIEBase, board->device);
    char link[32] = "link unknown";

    if (state.training) {
        strcpy(link, "training");
    } else if (state.speed) {
        if (state.maximum) {
            snprintf(link, sizeof(link), "Gen%u x%u (GPU max Gen%u)", (unsigned)state.speed,
                (unsigned)state.width, (unsigned)state.maximum);
        } else {
            snprintf(link, sizeof(link), "Gen%u x%u", (unsigned)state.speed, (unsigned)state.width);
        }
    }
    snprintf(s->line[PCI], LINE, "PCIe  %s  |  10de:%04lx  |  %s %u.%u", link, board->id,
        PCIEBase->lib_Node.ln_Name, (unsigned)PCIEBase->lib_Version, (unsigned)PCIEBase->lib_Revision);

    if (GetBoardAttrsA(board->device, tags) != 3) {
        strcpy(s->line[MEMORY], "BAR mappings unavailable");
    } else if (!bar0 || !bar1 || !size) {
        snprintf(s->line[MEMORY], LINE, "BAR0 %08lx   BAR1 %08lx   Missing %s mapping", bar0, bar1,
            !bar0 ? "register" : "framebuffer");
    } else {
        snprintf(s->line[MEMORY], LINE, "BAR0 %08lx   BAR1 %08lx (%lu MiB)", bar0, bar1, size >> 20);
    }
    strcpy(s->bars, s->line[MEMORY]);
}

static void memoryUsage(struct Sample* s, const struct NvidiaStatus* status)
{
    ULONG total = 0, available = ~0UL;
    struct TagItem tags[] = {{P96BD_TotalMemory, (ULONG)&total}, {P96BD_FreeMemory, (ULONG)&available}, {TAG_DONE, 0}};

    if (P96Base && p96GetBoardDataTagList(status->board, tags) > 0 && total && available <= total) {
        s->total = total;
        s->used = total - available;
        snprintf(s->line[MEMORY], LINE, "VRAM  %lu MiB   |   P96  %lu / %lu KiB used",
            status->vram_mib, s->used >> 10, total >> 10);
    } else {
        snprintf(s->line[MEMORY], LINE, "VRAM  %lu MiB   |   P96 pool  %lu KiB",
            status->vram_mib, status->p96_bytes >> 10);
    }
}

static const char* enabled(BOOL value)
{
    return value ? "on" : "off";
}

static void readSensors(struct Sample* s, const struct NvidiaStatus* status)
{
    char core[16] = "--", memory[16] = "--", temperature[16] = "--";

    if (status->core_khz) {
        snprintf(core, sizeof(core), "%lu", (status->core_khz + 500) / 1000);
    }
    if (status->memory_khz) {
        snprintf(memory, sizeof(memory), "%lu", (status->memory_khz + 500) / 1000);
    }
    if (status->temperature) {
        snprintf(temperature, sizeof(temperature), "%lu", status->temperature);
    }
    snprintf(s->line[SENSORS], LINE, "GPU %s C  |  Core %s MHz  |  MCLK %s MHz", temperature, core, memory);
}

static void readCard(struct Sample* s, struct Board* board)
{
    // Version 1.15 returns only the initial fields.
    struct NvidiaStatus status = {0};
    if (!NvidiaBase || NvidiaBase->lib_Version != 1 || NvidiaBase->lib_Revision < NV_STATUS_REVISION ||
        NvidiaBase->lib_NegSize < NV_STATUS_OFFSET) {
        strcpy(s->line[DISPLAY], "Live driver readings require nvidia.card 1.15 or later.");
        return;
    }
    LONG result = NvidiaReadStatus(board->device, &status, sizeof(status));

    if (result != NV_READY) {
        strcpy(s->line[DISPLAY], result == NV_BUSY ? "Driver busy" : "No active driver for this board");
        return;
    }
    memoryUsage(s, &status);
    readSensors(s, &status);

    const char* output = status.output == NV_DP ? "DisplayPort" : status.output == NV_DVI ? "DVI" : "HDMI/DVI";
    if (status.active) {
        snprintf(s->line[DISPLAY], LINE, "%s  %lux%lu  |  Pixel %lu kHz  |  ELD %s", output,
            status.width, status.height, status.pixel_hz / 1000, enabled(status.audio));
    } else {
        strcpy(s->line[DISPLAY], "Display inactive");
    }
    snprintf(s->line[ENGINES], LINE, "Copy %s   |   Fill %s   |   3D %s   |   RTG3D %s", enabled(status.copy),
        enabled(status.fill), enabled(status.graphics), enabled(status.registry));

    if (status.queue_error) {
        strcpy(s->line[QUEUE], "GPU queue fault");
    } else if (status.slots) {
        s->queued = status.queued;
        s->slots = status.slots;
        snprintf(s->line[QUEUE], LINE, "Queue  %lu / %lu slots   |   %lu submissions", s->queued, s->slots,
            status.submitted);
    } else {
        strcpy(s->line[QUEUE], "Asynchronous queue inactive");
    }
}

static void sample(struct Panel* p)
{
    struct Sample* s = &p->history[p->next];

    memset(s, 0, sizeof(*s));
    DateStamp(&s->time);
    if (p->count) {
        struct Board* board = &p->boards[p->selected];

        readPci(s, board);
        readCard(s, board);
    } else {
        strcpy(s->line[PCI], PCIEBase ? "No NVIDIA display controller found" : "PCI library unavailable");
        strcpy(s->line[DISPLAY], PCIEBase ? "Check that the PCI bus lists an NVIDIA display controller."
                                         : "Install pcie.library or bcmpcie.library version 2 or later.");
    }
    p->next = (p->next + 1) % HISTORY;
    if (p->samples < HISTORY) {
        ++p->samples;
    }
}

static BOOL checkFirmware(BPTR file)
{
    struct Gm206Blob files[GM206_GR_FILE_COUNT] = {0};
    struct Gm206GrFirmware parsed;
    BOOL ok = TRUE;

    for (unsigned i = 0; i < GM206_GR_FILE_COUNT; ++i) {
        char path[96] = "DEVS:Firmware/nvidia/gm206";
        if (!AddPart(path, (STRPTR)gm206GrFileNames[i], sizeof(path))) {
            break;
        }
        BPTR input = Open(path, MODE_OLDFILE);
        if (!input) {
            ok = FPrintf(file, (CONST_STRPTR)"Missing or unreadable   %s\n", (ULONG)path) >= 0;
            if (!ok) {
                break;
            }
            continue;
        }
        LONG bytes = Seek(input, 0, OFFSET_END) < 0 ? -1 : Seek(input, 0, OFFSET_BEGINNING);
        UBYTE* data = bytes > 0 && bytes <= 1024 * 1024 ? AllocVec(bytes, MEMF_PUBLIC) : NULL;

        if (data && Read(input, data, bytes) == bytes) {
            files[i] = (struct Gm206Blob){data, bytes};
        } else {
            FreeVec(data);
        }
        Close(input);
    }

    unsigned bad = inspectGm206GrFirmware(files, &parsed);
    if (ok) {
        if (bad == GM206_GR_FILE_COUNT) {
            ok = FPuts(file, "GM206 firmware   All 15 file formats checked\n") >= 0;
        } else {
            ok = FPrintf(file, (CONST_STRPTR)"First firmware check failure   %s\n", (ULONG)gm206GrFileNames[bad]) >= 0;
        }
    }
    for (unsigned i = 0; i < GM206_GR_FILE_COUNT; ++i) {
        FreeVec((APTR)files[i].bytes);
    }
    return ok;
}

static ULONG grayPen(unsigned level, RGBFTYPE format)
{
    if (format == RGBFB_R5G6B5PC) {
        UWORD word = ((level >> 3) << 11) | ((level >> 2) << 5) | (level >> 3);
        return __builtin_bswap16(word);
    }
    return level * 0x01010100UL | 255;
}

static ULONG colorPen(unsigned row, RGBFTYPE format)
{
    // Test separate color channels, both JAM modes and non-opaque alpha.
    static const ULONG colors[] = {
        0xff0000ff, 0x00ff00ff, 0x0000ffff, 0xffff00ff,
        0x00ffffff, 0xff00ffff, 0x234567ff, 0xf3ec12ff
    };
    ULONG color = colors[(row >> 1) & 7];
    if (format == RGBFB_R5G6B5PC) {
        UWORD word = (color & 0xf800) | ((color >> 13) & 0x07e0) | (color >> 27);
        return __builtin_bswap16(word);
    }

    return row & 16 ? (color & 0xffffff00) | ((row & 2) ? 127 : 0) : color;
}

enum DrawingTest { RECTANGLE, TEMPLATE, PATTERN, INVERT, COPY_RECT, DRAWING_TESTS };

// Use the same board and pens for both passes. Only the callbacks differ.
static BOOL compare2D(struct BoardInfo* board, RGBFTYPE format, enum DrawingTest test, BOOL color)
{
    enum { WIDTH = 256, HEIGHT = 256, GUARD = 512 };
    static const char* const names[] = {"FillRect", "BlitTemplate", "BlitPattern", "InvertRect", "BlitRect"};
    static UWORD tile[] = {0xaaaa, 0x5555, 0x8888, 0x2222};
    static UBYTE source[8][32];
    unsigned pitch = WIDTH * (format == RGBFB_CLUT ? 1 : format == RGBFB_R5G6B5PC ? 2 : 4);
    unsigned size = HEIGHT * pitch;
    unsigned span = size + 2 * GUARD;
    UBYTE* storage = board->AllocCardMem(board, 2 * span, FALSE, FALSE, 0, NULL, RGBFB_NONE);
    if (!storage) {
        PutStr("Could not allocate offscreen video memory.\n");
        return FALSE;
    }

    board->WaitBlitter(board);
    memset(storage, 0x5a, 2 * span);
    for (unsigned pass = 0; pass < 2; ++pass) {
        struct RenderInfo ri = {.Memory = storage + pass * span + GUARD, .BytesPerRow = pitch, .RGBFormat = format};
        __typeof__(board->FillRect) fill = pass ? board->FillRect : board->FillRectDefault;
        __typeof__(board->BlitTemplate) blit = pass ? board->BlitTemplate : board->BlitTemplateDefault;
        __typeof__(board->BlitPattern) pattern = pass ? board->BlitPattern : board->BlitPatternDefault;
        __typeof__(board->InvertRect) invert = pass ? board->InvertRect : board->InvertRectDefault;

        for (unsigned row = 0; row < 32; ++row) {
            ULONG pen = color ? colorPen(row, format) : grayPen((row << 3) | (row >> 2), format);
            ULONG background = color ? colorPen(row + 6, format) : grayPen(128, format);
            if (format == RGBFB_CLUT) {
                pen = color ? 255 - row * 7 : row * 8;
                background = 128;
            }
            WORD x = color ? 3 + (row & 7) : 3;
            WORD width = color ? 224 + (row & 15) : 240;
            if (test == TEMPLATE) {
                struct Template tm = {.Memory = source, .BytesPerRow = 32, .XOffset = color ? row & 15 : 5,
                    .DrawMode = row & 1, .FgPen = pen, .BgPen = background};
                for (unsigned y = 0; y < 8; ++y) {
                    for (unsigned b = 0; b < 32; ++b) {
                        source[y][b] = color ? y * 31 + b * 71 + row : 0x59 ^ row;
                    }
                }
                blit(board, &ri, &tm, x, row * 8, width, 8, 255, format);
            } else if (test == PATTERN) {
                struct Pattern pat = {.Memory = tile, .XOffset = row & 15, .YOffset = row & 3, .Size = 2,
                    .DrawMode = (row & 1) | ((row & 2) ? INVERSVID : 0),
                    .FgPen = pen, .BgPen = background};
                pattern(board, &ri, &pat, x, row * 8, width, 8, 255, format);
            } else {
                fill(board, &ri, x, row * 8, width, 8, pen, 255, format);
                if (test == INVERT) {
                    invert(board, &ri, 7, row * 8, 222, 8, 255, format);
                }
            }
        }
        if (test == COPY_RECT) {
            __typeof__(board->BlitRect) copy = pass ? board->BlitRect : board->BlitRectDefault;
            copy(board, &ri, 3, 5, 11, 13, 233, 239, 255, format);
        }
        board->WaitBlitter(board);
    }

    const UBYTE* reference = storage + GUARD;
    const UBYTE* actual = reference + span;
    unsigned first = 0;
    unsigned guards = 0;
    for (unsigned i = 0; i < GUARD; ++i) {
        guards += storage[i] != 0x5a;
        guards += storage[span + i] != 0x5a;
        guards += reference[size + i] != 0x5a;
        guards += actual[size + i] != 0x5a;
    }

    // Two untouched buffers would also compare equal.
    unsigned empty = 0;
    for (unsigned y = 0; y < HEIGHT; ++y) {
        unsigned x = 0;
        while (x < pitch && reference[y * pitch + x] == 0x5a) {
            ++x;
        }
        empty += x == pitch;
    }
    while (first < size && reference[first] == actual[first]) {
        ++first;
    }

    const BOOL hooked[] = {board->FillRect != board->FillRectDefault, board->BlitTemplate != board->BlitTemplateDefault,
        board->BlitPattern != board->BlitPatternDefault, board->InvertRect != board->InvertRectDefault,
        board->BlitRect != board->BlitRectDefault};
    const char* name = format == RGBFB_CLUT ? "CLUT8" : format == RGBFB_R5G6B5PC ? "RGB565PC" : "BGRA32";
    const char* pens = format == RGBFB_CLUT ? (color ? "descending" : "ascending") : (color ? "color" : "gray");
    printf("%s %s %s (%s): ", name, pens, names[test], hooked[test] ? "card" : "P96 default");
    if (first < size) {
        printf("row %u byte %u expected %02x got %02x, ", first / pitch, first % pitch, reference[first], actual[first]);
    }
    BOOL ok = first == size && !guards && !empty;
    printf("%u untouched rows, %u guard errors, %s\n", empty, guards, ok ? "match" : "FAIL");
    board->FreeCardMem(board, storage);
    return ok;
}

static struct BoardInfo* drawingBoard(struct Screen* screen)
{
    struct BoardInfo* board = NULL;
    if (screen && P96Base && NvidiaBase && nvidiaHasDrawingInterface(NvidiaBase)) {
        struct RenderInfo info = {0};
        struct BitMap* bitmap = screen->RastPort.BitMap;
        LONG lock = p96LockBitMap(bitmap, (UBYTE*)&info, sizeof(info));
        if (lock) {
            board = nvidiaDrawingBoard(NvidiaBase, &info);
            p96UnlockBitMap(bitmap, lock);
        }
    }

    return board;
}

static BOOL check2D(void)
{
    struct Screen* screen = LockPubScreen(NULL);
    struct BoardInfo* board = drawingBoard(screen);
    if (screen) {
        UnlockPubScreen(NULL, screen);
    }
    if (!board || !board->AllocCardMem || !board->FreeCardMem || !board->WaitBlitter ||
        !board->FillRect || !board->FillRectDefault || !board->BlitTemplate || !board->BlitTemplateDefault ||
        !board->BlitPattern || !board->BlitPatternDefault || !board->InvertRect || !board->InvertRectDefault) {
        PutStr("The public screen has no available NVIDIA drawing interface.\n");
        return FALSE;
    }

    printf("nvidia.card %u.%u offscreen comparison with Picasso96 defaults\n",
        NvidiaBase->lib_Version, NvidiaBase->lib_Revision);
    const RGBFTYPE formats[] = {RGBFB_R5G6B5PC, RGBFB_B8G8R8A8, RGBFB_CLUT};
    BOOL ok = TRUE;
    for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i) {
        if (!(board->RGBFormats & (1UL << formats[i]))) {
            continue;
        }
        for (enum DrawingTest test = RECTANGLE; test < DRAWING_TESTS; ++test) {
            if (test == COPY_RECT && (!board->BlitRect || !board->BlitRectDefault)) {
                continue;
            }
            if (formats[i] == RGBFB_CLUT && test != RECTANGLE && test != COPY_RECT) {
                continue;
            }
            if (!compare2D(board, formats[i], test, FALSE)) {
                ok = FALSE;
            }
            if (!compare2D(board, formats[i], test, TRUE)) {
                ok = FALSE;
            }
        }
    }
    return ok;
}

// Exercise the Intuition pen to true-color conversion before the card callbacks.
static BOOL checkPens(void)
{
    static const char* const names[] = {
        "Detail", "Block", "Text", "Shine", "Shadow", "Fill", "Fill text",
        "Background", "Highlight", "Bar detail", "Bar block", "Bar trim", "Bar contour"
    };
    if (GfxBase->LibNode.lib_Version < 39) {
        PutStr("CHECKPENS requires graphics.library V39.\n");
        return FALSE;
    }

    struct Screen* screen = LockPubScreen(NULL);
    if (!drawingBoard(screen)) {
        if (screen) {
            UnlockPubScreen(NULL, screen);
        }
        PutStr("The public screen has no available NVIDIA drawing interface.\n");
        return FALSE;
    }

    struct BitMap* front = screen->RastPort.BitMap;
    struct ColorMap* map = screen->ViewPort.ColorMap;
    struct DrawInfo* draw = GetScreenDrawInfo(screen);
    struct BitMap* bitmap = AllocBitMap(128, 16, GetBitMapAttr(front, BMA_DEPTH), BMF_CLEAR, front);
    BOOL ok = FALSE;

    if (map && map->Count >= 2 && draw && bitmap &&
        p96GetBitMapAttr(bitmap, P96BMA_RGBFORMAT) == p96GetBitMapAttr(front, P96BMA_RGBFORMAT)) {
        struct RastPort rp;
        InitRastPort(&rp);
        rp.BitMap = bitmap;
        SetDrMd(&rp, JAM2);
        UWORD bits[8][8];
        memset(bits, 0x55, sizeof(bits));
        unsigned tested = 0;
        unsigned failures = 0;
        printf("Role          Pen  Palette  Fill    Template\n");
        for (unsigned i = 0; i < draw->dri_NumPens && i < sizeof(names) / sizeof(*names); ++i) {
            UWORD pen = draw->dri_Pens[i];
            if (pen >= map->Count) {
                continue;
            }

            ULONG channels[3];
            GetRGB32(map, pen, 1, channels);
            ULONG rgb = ((channels[0] >> 24) << 16) | ((channels[1] >> 24) << 8) | (channels[2] >> 24);
            SetAPen(&rp, pen);
            SetBPen(&rp, pen ? 0 : 1);
            RectFill(&rp, 0, 0, 127, 7);
            BltTemplate(bits, 0, 16, &rp, 0, 8, 128, 8);
            ULONG fill = p96ReadPixel(&rp, 32, 4) & 0xffffff;
            ULONG text = p96ReadPixel(&rp, 33, 12) & 0xffffff;
            printf("%-12s %4u  %06lx   %06lx  %06lx\n", names[i], (unsigned)pen, rgb, fill, text);
            ++tested;
            if (fill != text) {
                ++failures;
            }
        }
        printf("%u roles, %u fill/template differences\n", tested, failures);
        ok = tested && !failures;
    } else {
        PutStr("No matching offscreen bitmap or screen palette.\n");
    }

    if (bitmap) {
        FreeBitMap(bitmap);
    }
    if (draw) {
        FreeScreenDrawInfo(screen, draw);
    }
    UnlockPubScreen(NULL, screen);
    return ok;
}

// Leave the last attempted operation visible even if the machine locks up.
static void reportStage(const char* stage)
{
    printf("RTG3D: %s\n", stage);
    fflush(stdout);
}

enum { TEST_WIDTH = 32, TEST_HEIGHT = 16 };

static LONG drawTestFrame(const struct RTG3DBinding* binding, RTG3DHandle program, RTG3DHandle buffer)
{
    const struct RTG3DOperations* ops = binding->operations;
    APTR context = binding->context;
    const struct RTG3DVertexAttrib position = {
        .buffer = buffer, .stride = 16, .components = 4, .type = 0x1406
    };
    const struct RTG3DBindings inputs = {.size = sizeof(inputs), .attribCount = 1, .attribs = &position};
    const struct RTG3DRasterState raster = {
        .size = sizeof(raster), .viewport = {0, 0, TEST_WIDTH, TEST_HEIGHT},
        .depthFar = 1, .frontFace = 0x901, .colorWriteMask = 15
    };
    const struct RTG3DCommand commands[] = {
        {.size = sizeof(*commands), .kind = RTG3D_CLEAR, .data.clear = {
            .rect = {0, 0, TEST_WIDTH, TEST_HEIGHT}, .mask = 0x4000, .color = {0, 0, 1, 1}, .colorWriteMask = 15}},
        {.size = sizeof(*commands), .kind = RTG3D_DRAW, .data.draw = {
            .program = program, .bindings = &inputs, .raster = &raster, .primitive = 4, .count = 6, .instanceCount = 1}}
    };

    reportStage("submit clear and draw");
    RTG3DFence fence = 0;
    LONG status = ops->submit(context, commands, 2, &fence);
    if (status != RTG3D_OK) {
        return status;
    }

    reportStage("wait for completion");
    status = ops->wait(context, fence);
    if (status != RTG3D_OK) {
        return status;
    }

    // Read the private drawable. Never present it to the Workbench bitmap.
    static UBYTE pixels[TEST_HEIGHT][TEST_WIDTH][4];
    struct RTG3DTransfer transfer = {
        .size = sizeof(transfer), .resource = RTG3D_DEFAULT_DRAWABLE, .width = TEST_WIDTH, .height = TEST_HEIGHT,
        .rowBytes = sizeof(pixels[0]), .byteCount = sizeof(pixels), .data = pixels
    };
    memset(pixels, 0, sizeof(pixels));
    reportStage("read back RGBA8");
    status = ops->readback(context, &transfer);
    if (status != RTG3D_OK) {
        return status;
    }

    unsigned errors = 0;
    for (unsigned y = 0; y < TEST_HEIGHT; ++y) {
        for (unsigned x = 0; x < TEST_WIDTH; ++x) {
            const UBYTE* p = pixels[y][x];
            unsigned green = x < TEST_WIDTH / 2 ? 255 : 0;
            if (p[0] || p[1] != green || p[2] != 255 - green || p[3] != 255) {
                if (!errors) {
                    printf("First mismatch at %u,%u: %02x %02x %02x %02x\n", x, y, p[0], p[1], p[2], p[3]);
                }
                ++errors;
            }
        }
    }
    printf("%u offscreen pixels, %u mismatches\n", TEST_WIDTH * TEST_HEIGHT, errors);
    return errors ? RTG3D_INVALID : RTG3D_OK;
}

static LONG testProgram(const struct RTG3DBinding* binding)
{
    const struct RTG3DOperations* ops = binding->operations;
    APTR context = binding->context;
    struct RTG3DCaps caps = {.size = sizeof(caps)};
    LONG status = ops->getCaps(context, &caps);
    if (status != RTG3D_OK) {
        return status;
    }
    if (!(caps.features & RTG3D_CAP_DRAWABLE_READBACK)) {
        return RTG3D_UNSUPPORTED;
    }

    static const char vs[] = "attribute vec4 position; void main() { gl_Position = position; }";
    static const char fs[] = "precision mediump float; void main() { gl_FragColor = vec4(0.,1.,0.,1.); }";
    const struct RTG3DShaderSource sources[] = {
        {RTG3D_VERTEX_SHADER, sizeof(vs) - 1, vs}, {RTG3D_FRAGMENT_SHADER, sizeof(fs) - 1, fs}
    };
    const struct RTG3DAttribBinding attrib = {"position", 0};
    const struct RTG3DProgramInfo info = {sizeof(info), 2, sources, 100, 1, &attrib};
    RTG3DHandle program, buffer;

    reportStage("compile and link GLSL ES 1.00");
    status = ops->createProgram(context, &info, &program);
    if (status != RTG3D_OK) {
        return status;
    }

    // Two triangles cover the left half, leaving the blue clear on the right.
    static const FLOAT vertices[][4] = {
        {-1, -1, 0, 1}, {0, -1, 0, 1}, {0, 1, 0, 1},
        {-1, -1, 0, 1}, {0, 1, 0, 1}, {-1, 1, 0, 1}
    };
    const struct RTG3DResourceInfo resource = {
        .size = sizeof(resource), .kind = RTG3D_BUFFER, .byteSize = sizeof(vertices)
    };
    reportStage("create vertex buffer");
    status = ops->createResource(context, &resource, &buffer);
    if (status == RTG3D_OK) {
        const struct RTG3DTransfer transfer = {
            .size = sizeof(transfer), .resource = buffer, .byteCount = sizeof(vertices), .data = (APTR)vertices
        };
        reportStage("upload vertices");
        status = ops->upload(context, &transfer);
        if (status == RTG3D_OK) {
            status = drawTestFrame(binding, program, buffer);
        }
        ops->destroyResource(context, buffer);
    }

    ops->destroyProgram(context, program);
    return status;
}

static BOOL test3D(void)
{
    struct Library* RTG3DBase = OpenLibrary("rtg3d.library", 1);
    if (!RTG3DBase) {
        PutStr("Cannot open rtg3d.library.\n");
        return FALSE;
    }

    struct Screen* screen = LockPubScreen(NULL);
    LONG status = RTG3D_NO_PROVIDER;
    if (drawingBoard(screen)) {
        const struct RTG3DOpenInfo info = {
            sizeof(info), RTG3D_ABI_VERSION, screen->RastPort.BitMap, GetVPModeID(&screen->ViewPort),
            TEST_WIDTH, TEST_HEIGHT
        };
        struct RTG3DBinding binding = {.size = sizeof(binding), .abiVersion = RTG3D_ABI_VERSION};
        reportStage("open private drawable");
        status = RTG3DOpen(&info, &binding);
        if (status == RTG3D_OK) {
            status = testProgram(&binding);
            reportStage("close drawable");
            RTG3DClose(&binding);
        }
    }

    if (screen) {
        UnlockPubScreen(NULL, screen);
    }
    CloseLibrary(RTG3DBase);
    printf("RTG3D result %ld\n", status);
    return status == RTG3D_OK;
}

static BOOL filePresent(const char* path)
{
    BPTR lock = Lock((STRPTR)path, ACCESS_READ);
    if (!lock) {
        return FALSE;
    }
    UnLock(lock);
    return TRUE;
}

static BOOL registryFile(BPTR file)
{
    const char* path = "LIBS:rtg3d.library";
    BPTR lock = Lock((STRPTR)path, ACCESS_READ);
    if (!lock) {
        LONG error = IoErr();
        return FPrintf(file, (CONST_STRPTR)"Cannot locate %s (DOS error %ld)\n", (ULONG)path, error) >= 0;
    }

    char name[256];
    if (NameFromLock(lock, name, sizeof(name))) {
        path = name;
    }

    struct FileInfoBlock* info = AllocDosObject(DOS_FIB, NULL);
    BOOL ok;
    if (!info) {
        ok = FPrintf(file, (CONST_STRPTR)"Registry on disk   %s\n", (ULONG)path) >= 0;
    } else if (Examine(lock, info)) {
        ok = FPrintf(file, (CONST_STRPTR)"Registry on disk   %s (%ld bytes)\n", (ULONG)path, info->fib_Size) >= 0;
    } else {
        LONG error = IoErr();
        ok = FPrintf(file, (CONST_STRPTR)"Cannot examine %s (DOS error %ld)\n", (ULONG)path, error) >= 0;
    }
    if (info) {
        FreeDosObject(DOS_FIB, info);
    }
    UnLock(lock);
    return ok;
}

static BOOL check3D(BPTR file, BOOL gm206)
{
    char stage[80] = {0};
    if (GetVar("NvidiaProviderTrial", stage, sizeof(stage), GVF_GLOBAL_ONLY) <= 0) {
        strcpy(stage, "unavailable");
    }
    if (FPrintf(file, (CONST_STRPTR)"Last provider stage   %s\n", (ULONG)stage) < 0) {
        return FALSE;
    }

    if (!registryFile(file)) {
        return FALSE;
    }

    struct Library* RTG3DBase = OpenLibrary("rtg3d.library", 1);
    struct Screen* screen = LockPubScreen(NULL);
    BOOL ok = TRUE;

    if (screen) {
        ULONG mode = GetVPModeID(&screen->ViewPort);
        ULONG width = screen->Width;
        ULONG height = screen->Height;
        struct BitMap* bitmap = screen->RastPort.BitMap;
        ULONG depth = GetBitMapAttr(bitmap, BMA_DEPTH);
        ULONG format = P96Base ? p96GetBitMapAttr(bitmap, P96BMA_RGBFORMAT) : 0;
        UnlockPubScreen(NULL, screen);

        const char* name = format == RGBFB_R5G6B5PC ? "RGB565PC" : format == RGBFB_B8G8R8A8 ? "BGRA32" :
            format == RGBFB_CLUT ? "CLUT8" : "other";
        ok = FPrintf(file, (CONST_STRPTR)"Public screen mode   %08lx   %lux%lux%lu\n", mode, width, height, depth) >= 0;
        if (ok && P96Base) {
            ok = FPrintf(file, (CONST_STRPTR)"P96 pixel format     %s (%lu)\n", (ULONG)name, format) >= 0;
        }
        if (ok && RTG3DBase && RTG3DBase->lib_NegSize >= 54 &&
            (RTG3DBase->lib_Version > 1 || RTG3DBase->lib_Revision >= 1)) {
            LONG result = RTG3DQueryMode(mode);
            ok = FPrintf(file, (CONST_STRPTR)"rtg3d.library %lu.%lu   %s (%ld)\n", (ULONG)RTG3DBase->lib_Version,
                (ULONG)RTG3DBase->lib_Revision, (ULONG)(result ? "No unique provider" : "Provider found"), result) >= 0;
        } else if (ok && RTG3DBase) {
            ok = FPrintf(file, (CONST_STRPTR)"rtg3d.library %lu.%lu   Mode query requires 1.1 or later\n",
                (ULONG)RTG3DBase->lib_Version, (ULONG)RTG3DBase->lib_Revision) >= 0;
        } else if (ok) {
            ok = FPuts(file, "Exec could not open rtg3d.library. Check the disk copy and reboot.\n") >= 0;
        }
    } else {
        ok = FPuts(file, "No public screen\n") >= 0;
    }
    if (RTG3DBase) {
        CloseLibrary(RTG3DBase);
    }

    if (ok && gm206) {
        const char* compiler = "LIBS:gm206glslc";
        if (!filePresent(compiler)) {
            compiler = filePresent("C:gm206glslc") ? "C:gm206glslc" : NULL;
        }
        if (FPrintf(file, (CONST_STRPTR)"Shader compiler          %s\n",
                (ULONG)(compiler ? compiler : "not found in LIBS: or C:")) < 0) {
            return FALSE;
        }

        static const char* const paths[] = {"LIBS:minigl.library", "LIBS:ogles2.library", "LIBS:ogles3.library"};
        for (unsigned i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
            if (FPrintf(file, (CONST_STRPTR)"%-24s %s\n", (ULONG)paths[i],
                    (ULONG)(filePresent(paths[i]) ? "present" : "not found")) < 0) {
                return FALSE;
            }
        }
        ok = checkFirmware(file);
    }
    return ok;
}

static BOOL reportLink(BPTR file, const struct NvidiaLinkCheck* link)
{
    static const char* const reasons[] = {
        [NV_LINK_OWNER] = "GPU ownership or resources unavailable",
        [NV_LINK_TOPOLOGY] = "could not isolate GPU and audio functions",
        [NV_LINK_GPU] = "GPU link or error checks failed",
        [NV_LINK_BRIDGE] = "bridge link or error checks failed",
        [NV_LINK_DISAGREE] = "bridge and GPU disagree",
        [NV_LINK_LIMIT] = "no faster permitted speed",
        [NV_LINK_SPEEDS] = "inconsistent supported speeds",
        [NV_LINK_AUDIO_OWNED] = "could not claim audio function",
        [NV_LINK_AUDIO_BUSY] = "audio function not idle",
        [NV_LINK_REFUSED] = "GPU not ready for retraining",
        [NV_LINK_RESTORED] = "restored initial speed",
        [NV_LINK_TRAINED] = "trained"
    };
    if (!link->reason || link->reason >= sizeof(reasons) / sizeof(*reasons)) {
        return TRUE;
    }
    if (FPrintf(file, (CONST_STRPTR)"PCIe startup   %s\n", (ULONG)reasons[link->reason]) < 0) {
        return FALSE;
    }
    if (link->initial && FPrintf(file, (CONST_STRPTR)"  Initial Gen%lu\n", (ULONG)link->initial) < 0) {
        return FALSE;
    }
    if (link->limit && FPrintf(file, (CONST_STRPTR)"  Common target Gen%lu, GPU limit Gen%lu\n",
            (ULONG)link->common, (ULONG)link->limit) < 0) {
        return FALSE;
    }
    for (unsigned gen = 3; gen >= 2; --gen) {
        if (link->attempted & (1u << gen)) {
            const char* result = link->selected == gen ? "stable" :
                (link->errors & (1u << gen)) ? "PCIe errors" : "training failed";
            if (FPrintf(file, (CONST_STRPTR)"  Gen%lu   %s\n", (ULONG)gen, (ULONG)result) < 0) {
                return FALSE;
            }
        }
    }
    return TRUE;
}

static BOOL reportVoltageFloor(BPTR file, const char* name, ULONG floor, ULONG ceiling)
{
    if (!floor) {
        return TRUE;
    }
    if (floor == ~0UL) {
        return FPrintf(file, (CONST_STRPTR)"%s curves        no matching GPIO voltage level\n", (ULONG)name) >= 0;
    }

    const char* warning = ceiling && floor > ceiling ? " above VMAP ceiling" : "";
    return FPrintf(file, (CONST_STRPTR)"%s curves        %lu uV GPIO floor (estimate)%s\n",
        (ULONG)name, floor, (ULONG)warning) >= 0;
}

static BOOL checkDisplay(BPTR file, const struct Board* board)
{
    if (board->id != 0x1401 || !NvidiaBase || NvidiaBase->lib_Version != 1 ||
        NvidiaBase->lib_Revision < NV_DISPLAY_CHECK_REVISION || NvidiaBase->lib_NegSize < NV_STATUS_OFFSET) {
        return TRUE;
    }

    struct NvidiaDisplayCheck check = {.lut_matches = -1};
    LONG result = NvidiaReadStatus(board->device, &check.status, sizeof(check));
    if (result == NV_READY && !reportLink(file, &check.link)) {
        return FALSE;
    }
    if (result == NV_READY && NvidiaBase->lib_Revision >= 35) {
        const struct NvidiaBlitCounts* counts = &check.blits;
        if (FPrintf(file, (CONST_STRPTR)"P96 copies   %lu GPU, %lu default, %lu sources outside VRAM\n"
                "P96 fills    %lu GPU, %lu default\nWaitBlitter  %lu calls, %lu with work pending\n",
                counts->copies, counts->copyDefaults, counts->externalSources, counts->fills,
                counts->fillDefaults, counts->waits, counts->pending) < 0) {
            return FALSE;
        }
    }
    if (result == NV_READY && check.status.queue_error && NvidiaBase->lib_Revision >= 27) {
        const struct NvidiaQueueFault* fault = &check.fault;
        if (FPrintf(file, (CONST_STRPTR)"Queue fault   FIFO %08lx GR %08lx trap %08lx status %08lx\n",
                fault->fifo, fault->graphics, fault->trap, fault->status) < 0) {
            return FALSE;
        }
        if (NvidiaBase->lib_Revision >= 32 && (fault->graphics & 0x00100000) &&
            FPrintf(file, (CONST_STRPTR)"GR data error %08lx method %08lx data %08lx%08lx\n",
                fault->dataError, fault->method, fault->dataHigh, fault->data) < 0) {
            return FALSE;
        }
        if (fault->units && FPrintf(file, (CONST_STRPTR)"MMU unit mask %08lx address %08lx%08lx info %08lx\n",
                fault->units, fault->addressHigh, fault->addressLow, fault->info) < 0) {
            return FALSE;
        }
    }
    if (result == NV_READY && check.initial_core_khz && check.initial_memory_khz) {
        if (FPrintf(file, (CONST_STRPTR)"At driver startup   core %lu MHz, MCLK %lu MHz\n",
                (check.initial_core_khz + 500) / 1000, (check.initial_memory_khz + 500) / 1000) < 0) {
            return FALSE;
        }
    }
    if (result == NV_READY && check.rated_core_khz &&
        FPrintf(file, (CONST_STRPTR)"VBIOS rated core    %lu MHz\n", (check.rated_core_khz + 500) / 1000) < 0) {
        return FALSE;
    }
    if (result == NV_READY && check.rated_pll_khz &&
        FPrintf(file, (CONST_STRPTR)"Rated PLL estimate  %lu kHz from %lu kHz, M %lu N %lu P %lu SDM %ld\n",
            check.rated_pll_khz, check.reference_khz, (ULONG)check.pll_m, (ULONG)check.pll_n,
            (ULONG)check.pll_p, (LONG)check.pll_sdm) < 0) {
        return FALSE;
    }
    if (result == NV_READY && check.boost_core_khz &&
        FPrintf(file, (CONST_STRPTR)"VBIOS boost core    %lu MHz\n", (check.boost_core_khz + 500) / 1000) < 0) {
        return FALSE;
    }
    if (result == NV_READY && check.rated_memory_khz &&
        FPrintf(file, (CONST_STRPTR)"VBIOS rated MCLK    %lu MHz\n", check.rated_memory_khz / 1000) < 0) {
        return FALSE;
    }
    if (result == NV_READY && check.requested_uv &&
        FPrintf(file, (CONST_STRPTR)"GPU VID request     %lu uV\n", check.requested_uv) < 0) {
        return FALSE;
    }
    if (result == NV_READY && check.speedo &&
        FPrintf(file, (CONST_STRPTR)"GPU speedo fuse     %lu\n", check.speedo) < 0) {
        return FALSE;
    }
    if (result == NV_READY && check.rated_curve_uv &&
        FPrintf(file, (CONST_STRPTR)"Rated clock curve   %lu uV before VID rounding\n", check.rated_curve_uv) < 0) {
        return FALSE;
    }
    if (result == NV_READY && check.boost_curve_uv &&
        FPrintf(file, (CONST_STRPTR)"Boost clock curve   %lu uV before VID rounding\n", check.boost_curve_uv) < 0) {
        return FALSE;
    }
    if (result == NV_READY && check.state_curve_uv &&
        FPrintf(file, (CONST_STRPTR)"Rated state curve   %lu uV at %lu.%02lu C before VID rounding\n",
            check.state_curve_uv, check.temperature_fixed >> 8, ((check.temperature_fixed & 255) * 100 + 128) >> 8) < 0) {
        return FALSE;
    }
    if (result == NV_READY && (check.rated_floor_uv || check.boost_floor_uv)) {
        if (check.voltage_ceiling_uv) {
            if (FPrintf(file, (CONST_STRPTR)"VMAP ceiling        %lu uV\n", check.voltage_ceiling_uv) < 0) {
                return FALSE;
            }
        } else if (FPuts(file, "VMAP ceiling        unavailable\n") < 0) {
            return FALSE;
        }

        if (!reportVoltageFloor(file, "Rated", check.rated_floor_uv, check.voltage_ceiling_uv) ||
            !reportVoltageFloor(file, "Boost", check.boost_floor_uv, check.voltage_ceiling_uv)) {
            return FALSE;
        }
    }
    if (result != NV_READY || check.lut_matches < 0) {
        return FPuts(file, "Display LUT   unavailable\n") >= 0;
    }
    if (check.lut_matches == NV_LUT_ENTRIES) {
        return FPuts(file, "Display LUT   257 linear entries verified\n") >= 0;
    }
    return FPrintf(file, (CONST_STRPTR)"Display LUT   first mismatch at %ld, channels %04lx %04lx %04lx\n",
        check.lut_matches, (ULONG)check.lut_rgb[0], (ULONG)check.lut_rgb[1], (ULONG)check.lut_rgb[2]) >= 0;
}

static BOOL writeLog(const struct Panel* p, BPTR file)
{
    BOOL ok = FPrintf(file, (CONST_STRPTR)"NvidiaControl   %s\n", (ULONG)p->names[p->selected]) >= 0;

    if (ok && NvidiaBase && (p->mask & (1u << PCI))) {
        ok = FPrintf(file, (CONST_STRPTR)"nvidia.card %lu.%lu\n", (ULONG)NvidiaBase->lib_Version,
            (ULONG)NvidiaBase->lib_Revision) >= 0;
    }
    const struct Sample* last = &p->history[(p->next + HISTORY - 1) % HISTORY];
    if (ok && (p->mask & (1u << PCI)) && last->bars[0] && strcmp(last->bars, last->line[MEMORY])) {
        ok = FPrintf(file, (CONST_STRPTR)"%s\n", (ULONG)last->bars) >= 0;
    }
    if (ok && (p->mask & (1u << ENGINES))) {
        ok = check3D(file, p->boards[p->selected].id == 0x1401);
    }
    if (ok && (p->mask & (1u << DISPLAY))) {
        ok = checkDisplay(file, &p->boards[p->selected]);
    }
    for (unsigned i = 0; ok && i < p->samples; ++i) {
        const struct Sample* s = &p->history[(p->next + HISTORY - p->samples + i) % HISTORY];
        ULONG minutes = s->time.ds_Minute;
        ok = FPrintf(file, (CONST_STRPTR)"\n%02ld:%02ld:%02ld\n", minutes / 60, minutes % 60,
            s->time.ds_Tick / TICKS_PER_SECOND) >= 0;

        for (unsigned j = 0; ok && j < GROUPS; ++j) {
            if ((p->mask & (1u << j)) && s->line[j][0]) {
                ok = FPrintf(file, (CONST_STRPTR)"%s\n", (ULONG)s->line[j]) >= 0;
            }
        }
    }
    return ok;
}

static BOOL exportLog(const struct Panel* p)
{
    BPTR file = Open("RAM:NvidiaControl.log", MODE_NEWFILE);
    if (!file) {
        return FALSE;
    }

    BOOL ok = writeLog(p, file);
    return Close(file) && ok;
}

// Keep the on-disk preferences independent of C structure layout.
static void loadPrefs(struct Panel* p)
{
    UBYTE prefs[4];

    p->mask = (1u << GROUPS) - 1;
    if (GetVar("NvidiaControl.prefs", (STRPTR)prefs, sizeof(prefs), GVF_GLOBAL_ONLY | GVF_BINARY_VAR) == 3 &&
        prefs[0] == 1 && prefs[1] < 4 && prefs[2] <= p->mask) {
        p->interval = prefs[1];
        p->mask = prefs[2];
    }
}

static BOOL storePrefs(const struct Panel* p, BOOL permanent)
{
    UBYTE prefs[] = {1, p->interval, p->mask};
    return SetVar("NvidiaControl.prefs", (STRPTR)prefs, sizeof(prefs),
        GVF_GLOBAL_ONLY | GVF_BINARY_VAR | (permanent ? GVF_SAVE_VAR : 0));
}

static void label(struct Panel* p, WORD y, const char* text)
{
    struct RastPort* rp = p->window->RPort;
    struct TextExtent extent;
    ULONG length = TextFit(rp, text, strlen(text), &extent, NULL, 1, p->width, rp->TxHeight);

    SetABPenDrMd(rp, p->draw->dri_Pens[TEXTPEN], p->draw->dri_Pens[BACKGROUNDPEN], JAM2);
    Move(rp, p->x, y + rp->TxBaseline);
    Text(rp, text, length);
    if (rp->cp_x < p->x + p->width) {
        SetAPen(rp, p->draw->dri_Pens[BACKGROUNDPEN]);
        RectFill(rp, rp->cp_x, y, p->x + p->width - 1, y + rp->TxHeight - 1);
    }
}

static void meter(struct Panel* p, WORD x, WORD y, WORD width, ULONG value, ULONG total)
{
    struct RastPort* rp = p->window->RPort;
    UWORD* pens = p->draw->dri_Pens;
    WORD inner = width - 2;
    WORD fill = total && value <= total ? (uint64_t)value * inner / total : 0;

    SetAPen(rp, pens[SHADOWPEN]);
    Move(rp, x, y + 5);
    Draw(rp, x, y);
    Draw(rp, x + width - 1, y);
    SetAPen(rp, pens[SHINEPEN]);
    Draw(rp, x + width - 1, y + 5);
    Draw(rp, x, y + 5);
    if (fill) {
        SetAPen(rp, pens[FILLPEN]);
        RectFill(rp, x + 1, y + 1, x + fill, y + 4);
    }
    if (fill < inner) {
        SetAPen(rp, pens[BACKGROUNDPEN]);
        RectFill(rp, x + fill + 1, y + 1, x + inner, y + 4);
    }
}

static void paint(struct Panel* p)
{
    const struct Sample* s = &p->history[(p->next + HISTORY - 1) % HISTORY];
    WORD y = p->y + p->row + 6;

    for (unsigned i = 0; i < GROUPS; ++i) {
        label(p, y, s->line[i]);
        y += p->row;
        if (i == MEMORY || i == QUEUE) {
            meter(p, p->x, y, p->width, i == MEMORY ? s->used : s->queued, i == MEMORY ? s->total : s->slots);
            y += 9;
        }
    }
    label(p, y + 2, p->message);
}

static BOOL gadgets(struct Panel* p, struct Screen* screen)
{
    struct Gadget* last = CreateContext(&p->gadgets);
    WORD half = p->width / 2;
    struct NewGadget g = {.ng_LeftEdge = p->x, .ng_TopEdge = p->y, .ng_Width = half - 3,
        .ng_Height = p->row + 3, .ng_TextAttr = screen->Font, .ng_VisualInfo = p->visual, .ng_GadgetID = BOARD};

    if (!last) {
        return FALSE;
    }
    if (p->count > 1) {
        last = CreateGadget(CYCLE_KIND, last, &g, GTCY_Labels, p->names, TAG_DONE);
    } else {
        last = CreateGadget(TEXT_KIND, last, &g, GTTX_Text, p->names[0], GTTX_Border, TRUE, TAG_DONE);
    }
    g.ng_GadgetID = INTERVAL;
    g.ng_LeftEdge += half + 3;
    last = CreateGadget(CYCLE_KIND, last, &g, GTCY_Labels, intervals, GTCY_Active, p->interval, TAG_DONE);

    WORD top = p->y + 8 * p->row + 28;
    g.ng_Flags = PLACETEXT_RIGHT;
    g.ng_Width = 26;
    for (unsigned i = 0; i < GROUPS; ++i) {
        g.ng_LeftEdge = p->x + (i % 3) * p->width / 3;
        g.ng_TopEdge = top + (i / 3) * (p->row + 4);
        g.ng_GadgetID = i;
        g.ng_GadgetText = (STRPTR)groups[i];
        last = CreateGadget(CHECKBOX_KIND, last, &g, GTCB_Checked, !!(p->mask & (1u << i)), TAG_DONE);
    }
    g.ng_Flags = PLACETEXT_IN;
    g.ng_TopEdge = top + 2 * p->row + 11;
    g.ng_Width = (p->width - 18) / 4;
    g.ng_Height = p->row + 5;
    for (unsigned i = 0; i < 4; ++i) {
        g.ng_LeftEdge = p->x + i * (g.ng_Width + 6);
        g.ng_GadgetID = SAVE + i;
        g.ng_GadgetText = (STRPTR)actions[i];
        last = CreateGadget(BUTTON_KIND, last, &g, TAG_DONE);
    }
    return last != NULL;
}

static void action(struct Panel* p, unsigned id, unsigned code)
{
    p->message = "Include in log";
    if (id < GROUPS) {
        p->mask ^= 1u << id;
    } else if (id == BOARD && code < p->count) {
        p->selected = code;
        p->next = p->samples = 0;
        sample(p);
    } else if (id == INTERVAL && code < 4) {
        p->interval = code;
        sample(p);
    } else if (id == SAVE || id == USE) {
        p->message = storePrefs(p, id == SAVE) ? (id == SAVE ? "Preferences saved" : "Preferences set for this boot")
                                               : "Could not write preferences";
    } else if (id == EXPORT) {
        p->message = !p->mask ? "Select at least one log group" :
            exportLog(p) ? "Saved RAM:NvidiaControl.log" : "Log export failed";
    }
    paint(p);
}

static void startTimer(struct timerequest* timer)
{
    timer->tr_node.io_Command = TR_ADDREQUEST;
    timer->tr_time.tv_secs = 1;
    timer->tr_time.tv_micro = 0;
    SendIO((struct IORequest*)timer);
}

static void runPanel(struct Panel* p, struct timerequest* timer)
{
    struct Window* window = p->window;
    ULONG timerBit = 1UL << timer->tr_node.io_Message.mn_ReplyPort->mp_SigBit;
    ULONG windowBit = 1UL << window->UserPort->mp_SigBit;
    unsigned elapsed = 0;
    BOOL running = TRUE;

    GT_RefreshWindow(window, NULL);
    p->message = "Include in log";
    sample(p);
    paint(p);
    startTimer(timer);
    while (running) {
        ULONG signals = Wait(timerBit | windowBit | SIGBREAKF_CTRL_C);
        struct IntuiMessage* message;

        if (signals & SIGBREAKF_CTRL_C) {
            break;
        }
        while ((message = GT_GetIMsg(window->UserPort))) {
            ULONG event = message->Class;
            unsigned code = message->Code;
            unsigned id = event == IDCMP_GADGETUP ? ((struct Gadget*)message->IAddress)->GadgetID : 0;
            GT_ReplyIMsg(message);

            if (event == IDCMP_CLOSEWINDOW || (event == IDCMP_GADGETUP && id == QUIT)) {
                running = FALSE;
                break;
            }
            if (event == IDCMP_REFRESHWINDOW) {
                GT_BeginRefresh(window);
                paint(p);
                GT_EndRefresh(window, TRUE);
            } else if (event == IDCMP_GADGETUP) {
                action(p, id, code);
                if (id == INTERVAL) {
                    elapsed = 0;
                }
            }
        }
        if ((signals & timerBit) && CheckIO((struct IORequest*)timer)) {
            WaitIO((struct IORequest*)timer);
            if (seconds[p->interval] && ++elapsed >= seconds[p->interval]) {
                elapsed = 0;
                sample(p);
                paint(p);
            }
            startTimer(timer);
        }
    }
    AbortIO((struct IORequest*)timer);
    WaitIO((struct IORequest*)timer);
}

static BOOL openPanel(struct Panel* p, struct Screen* screen, struct timerequest* timer)
{
    p->x = screen->WBorLeft + 8;
    p->y = screen->WBorTop + screen->Font->ta_YSize + 6;
    p->row = screen->Font->ta_YSize + 3;
    WORD width = 72 * screen->RastPort.TxWidth + 24;
    WORD height = p->y + 11 * p->row + 50 + screen->WBorBottom;

    if (width < 520) {
        width = 520;
    }
    if (width > screen->Width) {
        width = screen->Width;
    }
    if (width < 420 || height > screen->Height) {
        return FALSE;
    }
    p->width = width - p->x - screen->WBorRight - 8;
    p->draw = GetScreenDrawInfo(screen);
    p->visual = GetVisualInfo(screen, TAG_DONE);
    if (p->visual && p->draw && gadgets(p, screen)) {
        ULONG mask = BUTTONIDCMP | CYCLEIDCMP | CHECKBOXIDCMP | IDCMP_CLOSEWINDOW | IDCMP_REFRESHWINDOW;
        p->window = OpenWindowTags(NULL, WA_PubScreen, screen, WA_Title, "NvidiaControl", WA_Gadgets, p->gadgets,
            WA_Left, (screen->Width - width) / 2, WA_Top, (screen->Height - height) / 2, WA_Width, width,
            WA_Height, height, WA_Flags, WFLG_DRAGBAR | WFLG_CLOSEGADGET | WFLG_DEPTHGADGET | WFLG_ACTIVATE |
                WFLG_SIMPLE_REFRESH, WA_IDCMP, mask, TAG_DONE);
        if (p->window) {
            runPanel(p, timer);
            CloseWindow(p->window);
        }
    }
    FreeGadgets(p->gadgets);
    if (p->visual) {
        FreeVisualInfo(p->visual);
    }
    if (p->draw) {
        FreeScreenDrawInfo(screen, p->draw);
    }
    return p->window != NULL;
}

static BOOL monitor(struct Panel* p)
{
    struct MsgPort* port = CreateMsgPort();
    BOOL ok = FALSE;

    if (port) {
        struct timerequest* timer = (APTR)CreateIORequest(port, sizeof(*timer));

        if (timer) {
            if (!OpenDevice(TIMERNAME, UNIT_VBLANK, (struct IORequest*)timer, 0)) {
                struct Screen* screen = LockPubScreen(NULL);
                if (screen) {
                    ok = openPanel(p, screen, timer);
                    UnlockPubScreen(NULL, screen);
                }
                CloseDevice((struct IORequest*)timer);
            }
            DeleteIORequest((struct IORequest*)timer);
        }
        DeleteMsgPort(port);
    }
    return ok;
}

static void closeBase(struct Library* base)
{
    if (base) {
        CloseLibrary(base);
    }
}

int main(int argc, char** argv)
{
    IntuitionBase = (APTR)OpenLibrary("intuition.library", 37);
    GfxBase = (APTR)OpenLibrary("graphics.library", 37);
    GadToolsBase = OpenLibrary("gadtools.library", 37);
    PCIEBase = openNvidiaPci(SysBase);

    enumerate(&panel);
    if (panel.count) {
        NvidiaBase = OpenLibrary("nvidia.card", 1);
        if (NvidiaBase) {
            P96Base = OpenLibrary("Picasso96API.library", 2);
        }
    }
    BOOL ok = IntuitionBase && GfxBase;
    if (ok && argc == 2 && !stricmp(argv[1], "CHECK")) {
        panel.mask = (1u << GROUPS) - 1;
        do {
            panel.next = panel.samples = 0;
            sample(&panel);
            ok = writeLog(&panel, Output());
        } while (ok && ++panel.selected < panel.count);
    } else if (ok && argc == 2 && !stricmp(argv[1], "CHECK2D")) {
        ok = check2D();
    } else if (ok && argc == 2 && !stricmp(argv[1], "CHECKPENS")) {
        ok = checkPens();
    } else if (ok && argc == 2 && !stricmp(argv[1], "CHECK3D")) {
        ok = test3D();
    } else if (!ok) {
        PutStr("Cannot open intuition.library or graphics.library V37.\n");
    } else if (argc > 1) {
        printf("Expected one check. Received %d argument(s):", argc - 1);
        for (int i = 1; i < argc; ++i) {
            printf(" '%s'", argv[i]);
        }
        printf("\nRun one command at a time.\n"
            "  NvidiaControl CHECK\n"
            "  NvidiaControl CHECK2D\n"
            "  NvidiaControl CHECKPENS\n"
            "  NvidiaControl CHECK3D\n");
        ok = FALSE;
    } else if (ok) {
        loadPrefs(&panel);
        ok = GadToolsBase && monitor(&panel);
    }

    closeBase(P96Base);
    closeBase(NvidiaBase);
    closeBase(PCIEBase);
    closeBase(GadToolsBase);
    closeBase((APTR)GfxBase);
    closeBase((APTR)IntuitionBase);
    return ok ? RETURN_OK : RETURN_FAIL;
}
