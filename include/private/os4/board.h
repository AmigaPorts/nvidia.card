/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "os4/pci.h"
#include "os4/rtg.h"
#include "gm206_output.h"

enum { NVIDIA_MAX_MODES = 64 };

struct NvidiaResolution {
    struct NvidiaMode timing;
    struct LibResolution resolution;
    struct ModeInfo rgb16, rgb32;
};

struct NvidiaBoard {
    struct NvidiaBus bus;
    struct BoardInfo* info;
    struct TimeRequest* request;
    struct MsgPort* reply;
    struct TimerIFace* timer;
    ULONG frequency;
    struct SignalSemaphore lock;

    UBYTE* bios;
    UBYTE* edid;
    unsigned edid_size;
    struct Gm206Channel channel;
    struct Gm206Output output;
    struct NvidiaResolution* modes;
    unsigned count, clock_count;
    ULONG clocks[NVIDIA_MAX_MODES];
    const struct NvidiaMode* timing;
    struct Gm206Surface surface;
    struct Gm206Rect viewport;
    bool selected, visible, initialized;
};

bool openNvidiaDisplay(struct NvidiaBoard* card, struct ExecIFace* exec);
bool closeNvidiaDisplay(struct NvidiaBoard* card);
bool initNvidiaBoard(struct NvidiaBoard* card, ULONG firstID);
bool collectNvidiaModes(struct NvidiaBoard* card, ULONG firstID);
UWORD nvidiaPitch(UWORD width, RGBFTYPE format);
bool decodeNvidiaTiming(const UBYTE* descriptor, struct NvidiaMode* timing);
