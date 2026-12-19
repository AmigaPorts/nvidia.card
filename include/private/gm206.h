/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdbool.h>
#include "registers.h"

#define NVIDIA_MAX_HEADS 4
#define GM206_MAX_SORS 8

struct NvidiaHead {
    uint32_t output;
    uint32_t control;
    uint32_t pixel_clock_hz;
    uint16_t htotal;
    uint16_t vtotal;
    uint16_t hsync_end;
    uint16_t vsync_end;
    uint16_t hblank_end;
    uint16_t vblank_end;
    uint16_t hblank_start;
    uint16_t vblank_start;
    uint16_t hline;
    uint16_t vline;
};

struct NvidiaDisplay {
    uint32_t boot0;
    uint32_t head_count;
    uint32_t head_mask;
    struct NvidiaHead heads[NVIDIA_MAX_HEADS];
    uint8_t sor_mask;
    struct {
        uint8_t heads;
        uint8_t protocol;
    } sors[GM206_MAX_SORS];
};

enum NvidiaDisplayResult {
    NVIDIA_DISPLAY_OK,
    NVIDIA_DISPLAY_BAD_MAPPING,
    NVIDIA_DISPLAY_UNSUPPORTED_CHIP,
    NVIDIA_DISPLAY_BAD_HEADS
};

// Reads GM206's armed display state; does not acknowledge interrupts, change
// endian mode, reset the GPU, or write display/VRAM registers. Head availability
// is not a connected-monitor mask. The output is committed only on success.
enum NvidiaDisplayResult readGm206Display(const struct NvidiaRegisters* registers, struct NvidiaDisplay* display);

// Checks the raw sync-origin timing intervals. This does not establish that an
// output is connected, enabled, or progressive; connector/control state must
// also be checked before turning these intervals into a P96 display mode.
bool validNvidiaTiming(const struct NvidiaHead* head);

enum Gm206PostState { GM206_POST_UNKNOWN, GM206_POST_REQUIRED, GM206_POST_COMPLETE };

struct Gm206PostInfo {
    uint32_t scratch;
    bool crtc_read;
    uint8_t cr00, cr1a;
};

// The VBIOS sets scratch bit 1 on completing DEVINIT. Some boards require
// the secondary CRTC check. An inaccessible register leaves the state unknown.
enum Gm206PostState readGm206PostState(const struct NvidiaRegisters* registers,
    uint8_t (*read8)(void*, uint32_t), void (*write8)(void*, uint32_t, uint8_t), struct Gm206PostInfo* info);

#define GM206_PROM_SIZE (1024u * 1024u)
#define GM206_LEGACY_ROM_MAX (255u * 512u)
#define GM206_NO_AUX 31

struct Gm206Hdmi {
    uint8_t connector, heads, pads, links;
    uint8_t drive, aux;
    uint8_t type, lanes, rate;
    bool native_dp;
};

enum Gm206RouteState { GM206_ROUTE_INVALID, GM206_ROUTE_OFF, GM206_ROUTE_ASSIGNED };

struct Gm206SorRoute {
    uint8_t sor, links;
};

enum Gm206RouteState readGm206SorRoute(const struct NvidiaRegisters* registers,
    const struct Gm206Hdmi* output, struct Gm206SorRoute* route);

struct Gm206HdmiIo {
    struct NvidiaRegisters registers;
    void (*write32)(void* context, uint32_t offset, uint32_t value);
    void* timer;
    void (*delay)(void* timer, unsigned microseconds);
};

// Copy the physical head and transmitter capabilities into the idle core
// channel before it validates its first HDMI mode on this pair.
bool initGm206OutputCaps(const struct Gm206HdmiIo* io, unsigned head, unsigned sor);

struct Gm206PixelClock {
    uint32_t reg, hz;
    uint8_t m, n, p;
    uint16_t fraction;
};

bool calculateGm206PixelClock(const uint8_t* image, unsigned size, unsigned table,
    unsigned head, uint32_t hz, struct Gm206PixelClock* clock);

// Called for this head during the display supervisor's pixel-clock phase.
bool programGm206PixelClock(const struct Gm206HdmiIo* io, unsigned head, const struct Gm206PixelClock* clock);

// Exclusive PCI owner only. Bind an idle transmitter while preparing a mode;
// enabling the head and powering the output are separate operations.
struct Gm206PadBinding {
    unsigned base;
    uint8_t sor, links, saved[2];
};

bool bindGm206Hdmi(const struct Gm206HdmiIo* io, const struct Gm206Hdmi* output,
    struct Gm206PadBinding* binding);
bool unbindGm206Hdmi(const struct Gm206HdmiIo* io, struct Gm206PadBinding* binding);

unsigned copyGm206FirmwareRom(const struct Gm206HdmiIo* io, uint8_t* image, unsigned capacity);
unsigned copyGm206LegacyRom(const struct Gm206HdmiIo* io, uint8_t* image, unsigned capacity);
unsigned gm206HotplugLines(const uint8_t* image, unsigned size);
bool gm206DviConnector(unsigned type);
bool findGm206Port(const uint8_t* image, unsigned size, unsigned index, struct Gm206Hdmi* output);
bool findGm206Hdmi(const uint8_t* image, unsigned size, unsigned index, struct Gm206Hdmi* output);
bool readGm206HdmiEdid(const struct Gm206HdmiIo* io, const struct Gm206Hdmi* output, unsigned block, uint8_t* data);
