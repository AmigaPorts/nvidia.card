/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "pci.h"
#include "post.h"

#include <devices/timer.h>
#include <nvidia/draw.h>

struct ModeInfo;

struct G84Card {
    struct Node node;
    struct NvidiaPci pci;
    struct BoardInfo* board;
    struct ExecBase* exec;
    struct timerequest timer;
    UBYTE* memory;
    ULONG size, lut, vram_mib;
    struct G84Output output;
    ULONG head, frequency;
    struct G84Clock clocks[G84_PIXEL_CLOCK_COUNT];
    struct NvidiaTmdsScripts scripts[G84_PIXEL_CLOCK_COUNT];
    UBYTE* bios;
    ULONG bios_size;
    unsigned clock_count;
    const struct G84Clock* clock;
    BOOL initialized, channel, failed, visible;
    ULONG render_base, put, old_engines, old_fifo_irq, old_graph_irq;
    BOOL drawing, triangles;
    UBYTE render_program; /* Zero until bound, then one plus the number of texture units. */
    UBYTE render_format;
    struct G84RenderState render_state;
};

BOOL readG84Edid(struct G84Card* card, unsigned port, unsigned block, UBYTE* bytes);
BOOL acquireG84(struct G84Card* card);
BOOL releaseG84(struct G84Card* card);
BOOL startG84(struct G84Card* card);
BOOL programG84(struct G84Card* card, struct ModeInfo* mode);
BOOL panG84(struct G84Card* card, ULONG offset, ULONG pitch, UWORD width, UWORD height, UWORD x, UWORD y);
BOOL displayG84(struct G84Card* card, BOOL enabled);
BOOL switchG84Output(struct G84Card* card, BOOL enabled);
BOOL blankG84(struct G84Card* card);
void waitG84(struct G84Card* card, BOOL end);

enum { G84_DRAWING_BYTES = 0x90000 };
BOOL startG84Drawing(struct G84Card* card);
void stopG84Drawing(struct G84Card* card);
