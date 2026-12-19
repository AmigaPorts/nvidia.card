/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "g84.h"
#include "gm206.h"
#include "gm206_dp.h"
#include "gm206_firmware.h"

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
    unsigned pad_links, unsigned tx_link, unsigned head, uint32_t hz, struct NvidiaTmdsScripts* scripts);
bool findG84TmdsScripts(const uint8_t* image, unsigned size, unsigned table, const struct G84Output* output,
    unsigned head, uint32_t hz, struct NvidiaTmdsScripts* scripts);
bool runG84TmdsScript(const uint8_t* image, unsigned size, unsigned script, unsigned sor, const struct NvidiaPostIo* io);

struct Gm206ScriptTarget {
    unsigned head, sor, link;
    unsigned conditions;
    const struct Gm206HdmiIo* dp_io;
    unsigned aux;
};

// Validate the full call tree before doing I/O. Pass NULL for a read-only
// preflight of a script from the board's legacy VBIOS.
bool runGm206TmdsScript(const uint8_t* image, unsigned size, unsigned script,
    const struct Gm206ScriptTarget* target, const struct NvidiaPostIo* io);

struct Gm206TmdsMode {
    struct Gm206ScriptTarget target;
    struct NvidiaTmdsScripts scripts;
    struct Gm206PixelClock clock;
    struct Gm206DpLink dp;
};

bool prepareGm206DpMode(const uint8_t* image, const struct Gm206DisplayDirectory* directory,
    const struct Gm206Hdmi* port, unsigned head, unsigned sor, unsigned hz, unsigned width, unsigned total,
    const struct Gm206HdmiIo* io, struct Gm206TmdsMode* mode);

// Resolve one single-link HDMI mode before submitting it to the core channel.
bool prepareGm206TmdsMode(const uint8_t* image, const struct Gm206DisplayDirectory* directory,
    const struct Gm206Hdmi* port, unsigned head, unsigned sor, unsigned tx_link, uint32_t hz,
    struct Gm206TmdsMode* mode);

// Handle this head's work for one display supervisor phase. The caller owns
// the channel and acknowledges the hardware only after all head work succeeds.
// A NULL armed or pending mode means this transmitter is detached in that state.
bool runGm206TmdsPhase(const uint8_t* image, unsigned size, const struct NvidiaPostIo* firmware_io,
    const struct Gm206HdmiIo* display_io, unsigned head, unsigned phase, uint32_t head_events,
    const struct Gm206TmdsMode* armed, const struct Gm206TmdsMode* pending);

// Wait for the core channel's completion word while servicing supervisor
// requests for the selected head. The notifier view starts at that word.
bool waitGm206TmdsUpdate(const struct Gm206HdmiIo* display_io, const struct NvidiaRegisters* notifier,
    const struct NvidiaPostIo* firmware_io, const uint8_t* image, unsigned size, unsigned head,
    const struct Gm206TmdsMode* armed, const struct Gm206TmdsMode* pending);

/* With no I/O backend, validate all boot paths without accessing the GPU. */
bool runG84Post(const uint8_t* image, unsigned size, unsigned strap, const struct NvidiaPostIo* io, unsigned* failure);
