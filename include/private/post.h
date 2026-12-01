/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "g84.h"

/* Operations on the owned GPU. VGA ports refer to its local VGA aperture. */
struct NvidiaPostIo {
    void* context;
    uint32_t (*read)(void* context, uint32_t reg);
    void (*write)(void* context, uint32_t reg, uint32_t value);
    uint8_t (*read_byte)(void* context, uint32_t reg);
    void (*write_byte)(void* context, uint32_t reg, uint8_t value);
    void (*delay)(void* timer, unsigned microseconds);
    void* timer;
};

/* NV50 devinit inspects CR00 and CR1A before deciding whether to POST. */
bool readG84BootCrtc(const struct NvidiaPostIo* io, uint8_t* cr00, uint8_t* cr1a);

struct NvidiaTmdsScripts {
    unsigned init, off[2], on[2];
};

// Single-link TMDS. GM206's firmware matches the DCB pad even when a different
// transmitter drives it. Script offsets are relative to the legacy ROM image.
bool findNvidiaTmdsScripts(const uint8_t* image, unsigned size, unsigned table, unsigned pads,
    unsigned links, unsigned head, uint32_t hz, struct NvidiaTmdsScripts* scripts);
bool findG84TmdsScripts(const uint8_t* image, unsigned size, unsigned table, const struct G84Output* output,
    unsigned head, uint32_t hz, struct NvidiaTmdsScripts* scripts);
bool runG84TmdsScript(const uint8_t* image, unsigned size, unsigned script, unsigned sor, const struct NvidiaPostIo* io);

struct Gm206ScriptTarget {
    unsigned head, sor, link;
    unsigned conditions;
};

// Validate the full call tree before doing I/O. Pass NULL for a read-only
// preflight of a script from the board's legacy VBIOS.
bool runGm206TmdsScript(const uint8_t* image, unsigned size, unsigned script,
    const struct Gm206ScriptTarget* target, const struct NvidiaPostIo* io);

/* With no I/O backend, validate all boot paths without accessing the GPU. */
bool runG84Post(const uint8_t* image, unsigned size, unsigned strap, const struct NvidiaPostIo* io, unsigned* failure);
