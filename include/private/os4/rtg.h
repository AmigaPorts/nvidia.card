/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

// RTG 53 layout adapted from AmigaPorts/virtiogfx.card d7c413097e5f402866437ee1891c565dbf0d617d
// include/internal/os4/{board,mode}.h (MPL-2.0). See LICENSE.


#include <exec/exec.h>
#include <libraries/Picasso96.h>
#include <stddef.h>

struct BoardInfo;

// RTG 53 keeps the classic two-byte packing for objects shared with the
// monitor. Only the card-owned fields are used. See P96 Driver Development
// https://wiki.icomp.de/wiki/P96_Driver_Development
#pragma pack(push, 2)
enum { MODE_COUNT = 5, HIGH_COLOR = 2, TRUE_ALPHA = 4 };

struct ModeInfo {
    struct Node Node;
    UBYTE reserved[4];
    UWORD Width, Height;
    UBYTE Depth, Flags;
    UWORD HorTotal, HorBlankSize, HorSyncStart, HorSyncSize;
    UBYTE HorSyncSkew, HorEnableSkew;
    UWORD VerTotal, VerBlankSize, VerSyncStart, VerSyncSize;
    UBYTE clockData[2];
    ULONG PixelClock;
};

struct LibResolution {
    struct Node Node;
    char P96ID[6];
    char Name[22];
    ULONG DisplayID;
    UWORD Width, Height, Flags;
    struct ModeInfo* Modes[MODE_COUNT];
    struct BoardInfo* BoardInfo;
    APTR Private;
};
#pragma pack(pop)

_Static_assert(sizeof(struct ModeInfo) == 48, "RTG mode size");
_Static_assert(offsetof(struct ModeInfo, PixelClock) == 44, "RTG mode clock");
_Static_assert(sizeof(struct LibResolution) == 80, "RTG resolution size");
_Static_assert(offsetof(struct LibResolution, Modes) == 52, "RTG modes");

// OS4 rtg.library 53 shares the classic BoardInfo layout. The SDK's
// libraries/Picasso96.h defines RGB formats but omits the driver interface.
// Leave RTG-owned state untouched, including the default drawing vectors.
// This is a view into an object allocated by RTG, never its allocation size.
#pragma pack(push, 2)
struct BoardInfo {
    APTR RegisterBase;
    UBYTE* MemoryBase;
    APTR reservedMemory;
    ULONG MemorySize;
    STRPTR BoardName;
    UBYTE names[32];
    struct Library* CardBase;
    APTR ChipBase;
    struct ExecBase* ExecBase;
    UBYTE system[94];
    struct MinList ResolutionsList;
    ULONG BoardType, PaletteChipType, GraphicsControllerType;
    UWORD MoniSwitch, BitsPerCannon;
    ULONG Flags;
    UWORD SoftSpriteFlags;
    UBYTE sprite[6];
    UWORD BoardNum, RGBFormats;
    UWORD MaxHorValue[MODE_COUNT], MaxVerValue[MODE_COUNT];
    UWORD MaxHorResolution[MODE_COUNT], MaxVerResolution[MODE_COUNT];
    ULONG MaxMemorySize, MaxChunkSize, MemoryClock;
    ULONG PixelClockCount[MODE_COUNT];
    APTR memoryVectors[2];

    BOOL (*SetSwitch)(struct BoardInfo*, BOOL);
    void (*SetColorArray)(struct BoardInfo*, UWORD, UWORD);
    void (*SetDAC)(struct BoardInfo*, RGBFTYPE);
    void (*SetGC)(struct BoardInfo*, struct ModeInfo*, BOOL);
    void (*SetPanning)(struct BoardInfo*, UBYTE*, UWORD, WORD, WORD, RGBFTYPE);
    UWORD (*CalculateBytesPerRow)(struct BoardInfo*, UWORD, RGBFTYPE);
    APTR (*CalculateMemory)(struct BoardInfo*, APTR, RGBFTYPE);
    ULONG (*GetCompatibleFormats)(struct BoardInfo*, RGBFTYPE);
    BOOL (*SetDisplay)(struct BoardInfo*, BOOL);
    LONG (*ResolvePixelClock)(struct BoardInfo*, struct ModeInfo*, ULONG, RGBFTYPE);
    ULONG (*GetPixelClock)(struct BoardInfo*, struct ModeInfo*, ULONG, RGBFTYPE);
    void (*SetClock)(struct BoardInfo*);
    void (*SetMemoryMode)(struct BoardInfo*, RGBFTYPE);
    APTR maskVectors[3];
    void (*WaitVerticalSync)(struct BoardInfo*, BOOL);
    APTR drawingVectors[34];
    BOOL (*GetVSyncState)(struct BoardInfo*, BOOL);
    APTR featureVectors[17];

    struct ModeInfo* ModeInfo;
    RGBFTYPE RGBFormat;
    WORD XOffset, YOffset;
    UBYTE Depth, reserved;
    UWORD Border;
    ULONG Mask;
    struct {
        UBYTE Red, Green, Blue;
    } CLUT[256];
    UBYTE runtime[136];
    ULONG CardData[16];
    UBYTE* MemorySpaceBase;
    ULONG MemorySpaceSize;
};
#pragma pack(pop)

_Static_assert(offsetof(struct BoardInfo, ResolutionsList) == 158, "RTG resolutions");
_Static_assert(offsetof(struct BoardInfo, RGBFormats) == 200, "RTG formats");
_Static_assert(offsetof(struct BoardInfo, SetSwitch) == 282, "RTG switch");
_Static_assert(offsetof(struct BoardInfo, SetPanning) == 298, "RTG pan");
_Static_assert(offsetof(struct BoardInfo, WaitVerticalSync) == 346, "RTG sync");
_Static_assert(offsetof(struct BoardInfo, GetVSyncState) == 486, "RTG status");
_Static_assert(offsetof(struct BoardInfo, ModeInfo) == 558, "RTG mode");
_Static_assert(offsetof(struct BoardInfo, CLUT) == 578, "RTG palette");
_Static_assert(offsetof(struct BoardInfo, CardData) == 1482, "RTG private data");
_Static_assert(offsetof(struct BoardInfo, MemorySpaceSize) == 1550, "RTG memory size");
