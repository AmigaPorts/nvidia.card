/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stddef.h>
#include "gm206_2d.h"
#include "gm206_fifo.h"
#include "gm206_vram.h"

enum { GM206_CE_CLASS = 0xb0b5, GM206_CE_SUBCHANNEL = 4 };

struct Gm206CeRoute {
    unsigned index, engine, runlist, pbdma, reset_bit;
};

// Select an available dedicated CE0/CE1 runlist from the GPU's TOP table.
bool findGm206Ce(const struct NvidiaRegisters* registers, struct Gm206CeRoute* route);
bool findUnusedGm206Ce(const struct Gm206Fifo* fifo, uint32_t reset_mask, struct Gm206CeRoute* route);

// All addresses are canonical GPU VAs. Each submission binds class B0B5 on
// subchannel 4 and releases sequence at fence after completing the copies.
// scratch is an exclusive GPU-local staging area for overlapping rectangles.
// Returns the number of host-order command words; zero leaves output untouched.
size_t encodeGm206CeCopy(const struct Gm206Surface* src, const struct Gm206Surface* dst,
    struct Gm206Rect rect, unsigned x, unsigned y, uint64_t scratch, uint32_t scratch_bytes,
    uint64_t fence, uint32_t sequence, uint32_t* words, size_t capacity);

struct Gm206Ce {
    struct Gm206Queue queue;
    struct Gm206VramRange pixels;
    uint32_t scratch;
    unsigned engine;
    struct Gm206PacketSlot slots[GM206_CE_PACKET_SLOTS];
    unsigned head, count;
    uint32_t commands[1024];
};

// Includes the private queue, staging VRAM and worst-case VM table storage.
// The shared FIFO's USERD and the GR/PMU reservations are separate.
uint32_t sizeGm206Ce(uint32_t aperture_size);
bool openGm206Ce(struct Gm206Ce* ce, struct Gm206Fifo* fifo, const struct Gm206Memory* memory,
    struct Gm206VramRange owned, struct Gm206VramRange pixels);
enum Gm206Submit copyGm206Ce(struct Gm206Ce* ce, const struct Gm206Surface* src,
    const struct Gm206Surface* dst, struct Gm206Rect rect, unsigned x, unsigned y);
// Both supported formats are checked on private VRAM before installing
// FillRect. pen follows the 68k P96 byte order, as on the G84 backend.
bool verifyGm206CeFill(struct Gm206Ce* ce);
enum Gm206Submit fillGm206Ce(struct Gm206Ce* ce, const struct Gm206Surface* dst,
    struct Gm206Rect rect, uint32_t pen);
enum Gm206Submit deferGm206CeCopy(struct Gm206Ce* ce, const struct Gm206Surface* src,
    const struct Gm206Surface* dst, struct Gm206Rect rect, unsigned x, unsigned y);
enum Gm206Submit deferGm206CeFill(struct Gm206Ce* ce, const struct Gm206Surface* dst,
    struct Gm206Rect rect, uint32_t pen);
bool drainGm206Ce(struct Gm206Ce* ce);
bool closeGm206Ce(struct Gm206Ce* ce);
bool closeGm206CopyPackets(struct Gm206Queue* queue, struct Gm206PacketSlot* slots,
    unsigned capacity, unsigned* head, unsigned* count, unsigned engine);
