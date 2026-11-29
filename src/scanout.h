/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "pci.h"
#include "g84.h"

#include <devices/timer.h>

struct ModeInfo;

struct G84Clock {
    ULONG hz;
    UBYTE na, ma, nb, mb, p;
};

struct G84Card {
    struct Node node;
    struct NvidiaPci pci;
    struct BoardInfo* board;
    struct ExecBase* exec;
    struct timerequest timer;
    UBYTE* memory;
    ULONG size, lut;
    struct G84Output output;
    ULONG head, frequency;
    const struct G84Clock* clock;
    BOOL initialized, channel, failed, visible;
};

BOOL acquireG84(struct G84Card* card);
BOOL releaseG84(struct G84Card* card);
BOOL startG84(struct G84Card* card);
BOOL programG84(struct G84Card* card, struct ModeInfo* mode);
BOOL panG84(struct G84Card* card, ULONG offset, ULONG pitch, UWORD width, UWORD height, UWORD x, UWORD y);
BOOL displayG84(struct G84Card* card, BOOL enabled);
BOOL blankG84(struct G84Card* card);
void waitG84(struct G84Card* card, BOOL end);
extern const struct G84Clock g84Clocks[];
extern const unsigned g84ClockCount;
