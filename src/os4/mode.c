/* SPDX-License-Identifier: MPL-2.0 */
/* EDID decoding, standard and CTA timings adapted from AmigaPorts/P96Modes
 * d41f5f0b704b6a020fb4632d95b941bb0761d7d0 src/timing.c (MPL-2.0).
 * RTG mode layout follows AmigaPorts/virtiogfx.card src/os4/mode.c
 * d7c413097e5f402866437ee1891c565dbf0d617d (MPL-2.0). See LICENSE. */
#include "os4/board.h"

#include <interfaces/exec.h>

// Timing data adapted from X.Org xf86EdidModes.c, revision 0ea9b595891f2f31915538192961f3404d9ca699.
// Keep its MIT notice in the distributed program.
static const char timingLicense[] __attribute__((used)) =
    "Copyright 2006 Luc Verhaegen.\n"
    "Copyright 2008 Red Hat, Inc.\n"
    "\n"
    "Permission is hereby granted, free of charge, to any person obtaining a\n"
    "copy of this software and associated documentation files (the \"Software\"),\n"
    "to deal in the Software without restriction, including without limitation\n"
    "the rights to use, copy, modify, merge, publish, distribute, sub license,\n"
    "and/or sell copies of the Software, and to permit persons to whom the\n"
    "Software is furnished to do so, subject to the following conditions:\n"
    "\n"
    "The above copyright notice and this permission notice (including the\n"
    "next paragraph) shall be included in all copies or substantial portions\n"
    "of the Software.\n"
    "\n"
    "THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR\n"
    "IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,\n"
    "FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL\n"
    "THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER\n"
    "LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING\n"
    "FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER\n"
    "DEALINGS IN THE SOFTWARE.\n";

enum { PUBLIC_MODE = 2, NEGATIVE_H = 8, NEGATIVE_V = 16 };

static const struct {
    unsigned vic;
    struct NvidiaMode mode;
} progressive[] = {
    {1, {640, 480, 800, 525, 656, 490, 752, 492, 25175000, 24, true, true}},
    {2, {720, 480, 858, 525, 736, 489, 798, 495, 27000000, 24, true, true}},
    {3, {720, 480, 858, 525, 736, 489, 798, 495, 27000000, 24, true, true}},
    {4, {1280, 720, 1650, 750, 1390, 725, 1430, 730, 74250000, 24, false, false}},
    {16, {1920, 1080, 2200, 1125, 2008, 1084, 2052, 1089, 148500000, 24, false, false}},
    {17, {720, 576, 864, 625, 732, 581, 796, 586, 27000000, 24, true, true}},
    {18, {720, 576, 864, 625, 732, 581, 796, 586, 27000000, 24, true, true}},
    {19, {1280, 720, 1980, 750, 1720, 725, 1760, 730, 74250000, 24, false, false}},
    {31, {1920, 1080, 2640, 1125, 2448, 1084, 2492, 1089, 148500000, 24, false, false}},
    {32, {1920, 1080, 2750, 1125, 2558, 1084, 2602, 1089, 74250000, 24, false, false}},
    {33, {1920, 1080, 2640, 1125, 2448, 1084, 2492, 1089, 74250000, 24, false, false}},
    {34, {1920, 1080, 2200, 1125, 2008, 1084, 2052, 1089, 74250000, 24, false, false}},
};

// Established bits 0..15 are EDID bytes 35 and 36 in order, bit 16 is
// byte 37 bit 7. A zero mask requires an explicit standard timing ID.
// Prefer 60 Hz within a resolution when both rates are advertised.
static const struct {
    unsigned refresh;
    unsigned established;
    struct NvidiaMode mode;
} standardTimings[] = {
    {85, 0x00000, {640, 400, 832, 445, 672, 401, 736, 404, 31500000, 24, true, false}},
    {60, 0x00020, {640, 480, 800, 525, 656, 490, 752, 492, 25175000, 24, true, true}},
    {67, 0x00010, {640, 480, 864, 525, 704, 483, 768, 486, 30240000, 24, true, true}},
    {72, 0x00008, {640, 480, 832, 520, 664, 489, 704, 492, 31500000, 24, true, true}},
    {75, 0x00004, {640, 480, 840, 500, 656, 481, 720, 484, 31500000, 24, true, true}},
    {85, 0x00000, {640, 480, 832, 509, 696, 481, 752, 484, 36000000, 24, true, true}},
    {70, 0x00080, {720, 400, 900, 449, 738, 412, 846, 414, 28320000, 24, true, false}},
    {88, 0x00040, {720, 400, 900, 449, 738, 421, 846, 423, 35500000, 24, true, true}},
    {60, 0x00001, {800, 600, 1056, 628, 840, 601, 968, 605, 40000000, 24, false, false}},
    {56, 0x00002, {800, 600, 1024, 625, 824, 601, 896, 603, 36000000, 24, false, false}},
    {72, 0x08000, {800, 600, 1040, 666, 856, 637, 976, 643, 50000000, 24, false, false}},
    {75, 0x04000, {800, 600, 1056, 625, 816, 601, 896, 604, 49500000, 24, false, false}},
    {85, 0x00000, {800, 600, 1048, 631, 832, 601, 896, 604, 56250000, 24, false, false}},
    {75, 0x02000, {832, 624, 1152, 667, 864, 625, 928, 628, 57284000, 24, true, true}},
    {60, 0x00800, {1024, 768, 1344, 806, 1048, 771, 1184, 777, 65000000, 24, true, true}},
    {70, 0x00400, {1024, 768, 1328, 806, 1048, 771, 1184, 777, 75000000, 24, true, true}},
    {75, 0x00200, {1024, 768, 1312, 800, 1040, 769, 1136, 772, 78750000, 24, false, false}},
    {85, 0x00000, {1024, 768, 1376, 808, 1072, 769, 1168, 772, 94500000, 24, false, false}},
    {75, 0x00000, {1152, 864, 1600, 900, 1216, 865, 1344, 868, 108000000, 24, false, false}},
    {75, 0x10000, {1152, 870, 1456, 915, 1200, 873, 1328, 876, 100000000, 24, false, false}},
    {60, 0x00000, {1280, 720, 1650, 750, 1390, 725, 1430, 730, 74250000, 24, false, false}},
    {60, 0x00000, {1280, 800, 1680, 831, 1352, 803, 1480, 809, 83500000, 24, true, false}},
    {75, 0x00000, {1280, 800, 1696, 838, 1360, 803, 1488, 809, 106500000, 24, true, false}},
    {85, 0x00000, {1280, 800, 1712, 843, 1360, 803, 1496, 809, 122500000, 24, true, false}},
    {60, 0x00000, {1280, 960, 1800, 1000, 1376, 961, 1488, 964, 108000000, 24, false, false}},
    {85, 0x00000, {1280, 960, 1728, 1011, 1344, 961, 1504, 964, 148500000, 24, false, false}},
    {60, 0x00000, {1280, 1024, 1688, 1066, 1328, 1025, 1440, 1028, 108000000, 24, false, false}},
    {75, 0x00100, {1280, 1024, 1688, 1066, 1296, 1025, 1440, 1028, 135000000, 24, false, false}},
    {85, 0x00000, {1280, 1024, 1728, 1072, 1344, 1025, 1504, 1028, 157500000, 24, false, false}},
    {60, 0x00000, {1400, 1050, 1864, 1089, 1488, 1053, 1632, 1057, 121750000, 24, true, false}},
    {75, 0x00000, {1400, 1050, 1896, 1099, 1504, 1053, 1648, 1057, 156000000, 24, true, false}},
    {85, 0x00000, {1400, 1050, 1912, 1105, 1504, 1053, 1656, 1057, 179500000, 24, true, false}},
    {60, 0x00000, {1440, 900, 1904, 934, 1520, 903, 1672, 909, 106500000, 24, true, false}},
    {75, 0x00000, {1440, 900, 1936, 942, 1536, 903, 1688, 909, 136750000, 24, true, false}},
    {85, 0x00000, {1440, 900, 1952, 948, 1544, 903, 1696, 909, 157000000, 24, true, false}},
    {60, 0x00000, {1600, 1200, 2160, 1250, 1664, 1201, 1856, 1204, 162000000, 24, false, false}},
    {65, 0x00000, {1600, 1200, 2160, 1250, 1664, 1201, 1856, 1204, 175500000, 24, false, false}},
    {70, 0x00000, {1600, 1200, 2160, 1250, 1664, 1201, 1856, 1204, 189000000, 24, false, false}},
    {75, 0x00000, {1600, 1200, 2160, 1250, 1664, 1201, 1856, 1204, 202500000, 24, false, false}},
    {85, 0x00000, {1600, 1200, 2160, 1250, 1664, 1201, 1856, 1204, 229500000, 24, false, false}},
    {60, 0x00000, {1680, 1050, 2240, 1089, 1784, 1053, 1960, 1059, 146250000, 24, true, false}},
    {75, 0x00000, {1680, 1050, 2272, 1099, 1800, 1053, 1976, 1059, 187000000, 24, true, false}},
    {85, 0x00000, {1680, 1050, 2288, 1105, 1808, 1053, 1984, 1059, 214750000, 24, true, false}},
    {60, 0x00000, {1792, 1344, 2448, 1394, 1920, 1345, 2120, 1348, 204750000, 24, true, false}},
    {75, 0x00000, {1792, 1344, 2456, 1417, 1888, 1345, 2104, 1348, 261000000, 24, true, false}},
    {60, 0x00000, {1856, 1392, 2528, 1439, 1952, 1393, 2176, 1396, 218250000, 24, true, false}},
    {75, 0x00000, {1856, 1392, 2560, 1500, 1984, 1393, 2208, 1396, 288000000, 24, true, false}},
    {60, 0x00000, {1920, 1080, 2200, 1125, 2008, 1084, 2052, 1089, 148500000, 24, false, false}},
    {60, 0x00000, {1920, 1200, 2592, 1245, 2056, 1203, 2256, 1209, 193250000, 24, true, false}},
    {75, 0x00000, {1920, 1200, 2608, 1255, 2056, 1203, 2264, 1209, 245250000, 24, true, false}},
    {85, 0x00000, {1920, 1200, 2624, 1262, 2064, 1203, 2272, 1209, 281250000, 24, true, false}},
    {60, 0x00000, {1920, 1440, 2600, 1500, 2048, 1441, 2256, 1444, 234000000, 24, true, false}},
    {75, 0x00000, {1920, 1440, 2640, 1500, 2064, 1441, 2288, 1444, 297000000, 24, true, false}},
};

UWORD nvidiaPitch(UWORD width, RGBFTYPE format)
{
    unsigned bytes = format == RGBFB_R5G6B5PC ? 2 : format == RGBFB_B8G8R8A8 ? 4 : 0;
    unsigned pitch = (width * bytes + 255) & ~255u;
    return pitch <= UINT16_MAX ? pitch : 0;
}

bool decodeNvidiaTiming(const UBYTE* d, struct NvidiaMode* timing)
{
    // Only progressive separate-sync descriptors without stereo or borders.
    if (!d || !timing || (d[17] & 0xf9) != 0x18 || d[15] || d[16]) {
        return false;
    }

    struct NvidiaMode t = {
        .pixel_clock_hz = (d[0] | d[1] << 8) * 10000u,
        .width = d[2] | (d[4] & 0xf0u) << 4,
        .height = d[5] | (d[7] & 0xf0u) << 4,
        .negative_hsync = !(d[17] & 2),
        .negative_vsync = !(d[17] & 4),
        .output_depth = 24
    };
    t.htotal = t.width + (d[3] | (d[4] & 15u) << 8);
    t.vtotal = t.height + (d[6] | (d[7] & 15u) << 8);
    t.hsync_start = t.width + (d[8] | (d[11] & 0xc0u) << 2);
    t.hsync_end = t.hsync_start + (d[9] | (d[11] & 0x30u) << 4);
    t.vsync_start = t.height + ((d[10] >> 4) | (d[11] & 12u) << 2);
    t.vsync_end = t.vsync_start + ((d[10] & 15u) | (d[11] & 3u) << 4);

    if (!t.pixel_clock_hz || !t.width || !t.height || t.hsync_start <= t.width ||
        t.hsync_end <= t.hsync_start || t.htotal <= t.hsync_end || t.vsync_start <= t.height ||
        t.vsync_end <= t.vsync_start || t.vtotal <= t.vsync_end) {
        return false;
    }

    *timing = t;
    return true;
}

static bool fits(const struct BoardInfo* board, const struct NvidiaMode* timing, RGBFTYPE format)
{
    unsigned pitch = nvidiaPitch(timing->width, format);
    return pitch && timing->height <= board->MemorySize / pitch;
}

static void addTiming(struct NvidiaBoard* card, const struct Gm206DisplayDirectory* directory,
    const struct NvidiaMode* timing)
{
    if (card->count == NVIDIA_MAX_MODES || !fits(card->info, timing, RGBFB_R5G6B5PC)) {
        return;
    }
    for (unsigned i = 0; i < card->count; ++i) {
        const struct NvidiaMode* mode = &card->modes[i].timing;
        if (mode->width == timing->width && mode->height == timing->height) {
            return;
        }
    }

    struct Gm206Output* out = &card->output;
    struct Gm206TmdsMode pending;
    if (out->port.native_dp) {
        if (out->binding.links != 1 || !prepareGm206DpMode(out->rom, directory, &out->port,
                out->head, out->binding.sor, timing->pixel_clock_hz, timing->width, timing->htotal,
                &out->display, &pending)) {
            return;
        }
    } else if (!prepareGm206TmdsMode(out->rom, directory, &out->port, out->head,
                   out->binding.sor, out->binding.links & 1 ? 1 : 2, timing->pixel_clock_hz, &pending)) {
        return;
    }

    UBYTE methods[GM206_MODE_COMMAND_BYTES];
    struct NvidiaMode resolved = *timing;
    resolved.pixel_clock_hz = pending.clock.hz;
    if (encodeGm206Mode(out->head, &resolved, methods, sizeof(methods))) {
        card->modes[card->count++].timing = *timing;
    }
}

static bool checksum(const UBYTE* block)
{
    UBYTE sum = 0;
    for (unsigned i = 0; i < 128; ++i) {
        sum += block[i];
    }
    return !sum;
}

static bool matchesStandard(const UBYTE* id, unsigned revision, const struct NvidiaMode* mode, unsigned refresh)
{
    if (!id[0] || (id[0] == 1 && id[1] == 1) || refresh != 60 + (id[1] & 63u)) {
        return false;
    }

    unsigned width = (id[0] + 31u) * 8u;
    if (width != mode->width) {
        return false;
    }

    switch (id[1] >> 6) {
        case 0:
            return mode->height == (revision >= 3 ? width * 10 / 16 : width);
        case 1:
            return mode->height == width * 3 / 4;
        case 2:
            return mode->height == width * 4 / 5;
        default:
            return mode->height == width * 9 / 16;
    }
}

static void standardModes(struct NvidiaBoard* card, const struct Gm206DisplayDirectory* directory, const UBYTE* base)
{
    unsigned bits = base[35] | (unsigned)base[36] << 8 | (unsigned)(base[37] & 128) << 9;
    for (unsigned i = 0; i < sizeof(standardTimings) / sizeof(standardTimings[0]); ++i) {
        const struct NvidiaMode* mode = &standardTimings[i].mode;
        if (standardTimings[i].established & bits) {
            addTiming(card, directory, mode);
            continue;
        }

        for (unsigned pos = 38; pos < 54; pos += 2) {
            if (matchesStandard(base + pos, base[19], mode, standardTimings[i].refresh)) {
                addTiming(card, directory, mode);
                break;
            }
        }
    }
}

static void detailedModes(struct NvidiaBoard* card, const struct Gm206DisplayDirectory* directory,
    const UBYTE* block, unsigned offset)
{
    for (; offset + 18 <= 127; offset += 18) {
        struct NvidiaMode timing;
        if (decodeNvidiaTiming(block + offset, &timing)) {
            addTiming(card, directory, &timing);
        }
    }
}

static void extensionModes(struct NvidiaBoard* card, const struct Gm206DisplayDirectory* directory,
    const UBYTE* block)
{
    unsigned end = block[2];
    if (block[0] != 2 || end < 4 || end > 127 || !checksum(block)) {
        return;
    }

    uint64_t codes = 0;
    if (block[1] >= 3) {
        for (unsigned pos = 4; pos < end;) {
            UBYTE header = block[pos++];
            unsigned length = header & 31;
            if (length > end - pos) {
                return;
            }

            if ((header >> 5) == 2) {
                for (unsigned i = 0; i < length; ++i) {
                    unsigned vic = block[pos + i] & 127;
                    if (vic < 64) {
                        codes |= UINT64_C(1) << vic;
                    }
                }
            }
            pos += length;
        }
    }

    detailedModes(card, directory, block, end);
    for (unsigned i = 0; i < sizeof(progressive) / sizeof(progressive[0]); ++i) {
        if (codes & (UINT64_C(1) << progressive[i].vic)) {
            addTiming(card, directory, &progressive[i].mode);
        }
    }
}

static void buildResolution(struct NvidiaResolution* entry, struct BoardInfo* board, ULONG id)
{
    const struct NvidiaMode* t = &entry->timing;
    struct LibResolution* r = &entry->resolution;
    *r = (struct LibResolution){
        .P96ID = {'P', '9', '6', '-', '0', ':'},
        .Name = "GTX 960", .DisplayID = id,
        .Width = t->width, .Height = t->height, .Flags = PUBLIC_MODE, .BoardInfo = board
    };
    r->P96ID[4] += board->BoardNum;
    r->Node.ln_Name = (STRPTR)r->P96ID;
    entry->rgb16 = (struct ModeInfo){
        .Width = t->width, .Height = t->height, .Depth = 16,
        .Flags = (t->negative_hsync ? NEGATIVE_H : 0) | (t->negative_vsync ? NEGATIVE_V : 0),
        .HorTotal = t->htotal, .HorSyncStart = t->hsync_start - t->width,
        .HorSyncSize = t->hsync_end - t->hsync_start,
        .VerTotal = t->vtotal, .VerSyncStart = t->vsync_start - t->height,
        .VerSyncSize = t->vsync_end - t->vsync_start, .PixelClock = t->pixel_clock_hz
    };
    r->Modes[HIGH_COLOR] = &entry->rgb16;
    if (fits(board, t, RGBFB_B8G8R8A8)) {
        entry->rgb32 = entry->rgb16;
        entry->rgb32.Depth = 32;
        r->Modes[TRUE_ALPHA] = &entry->rgb32;
    }
}

bool collectNvidiaModes(struct NvidiaBoard* card, ULONG firstID)
{
    const UBYTE* base = card->edid;
    struct Gm206DisplayDirectory directory;
    if (!base || card->edid_size < 128 || base[0] || base[7] || base[18] != 1 || !checksum(base) ||
        card->info->BoardNum > 9 || card->modes || firstID > UINT32_MAX - NVIDIA_MAX_MODES * 0x10000 ||
        !readGm206DisplayDirectory(card->output.rom, card->output.rom_size, &directory)) {
        return false;
    }
    for (unsigned i = 1; i < 7; ++i) {
        if (base[i] != 255) {
            return false;
        }
    }

    const struct TagItem tags[] = {
        {AVT_Type, MEMF_SHARED}, {AVT_ClearWithValue, 0}, {TAG_DONE, 0}
    };
    card->modes = card->bus.exec->AllocVecTagList(NVIDIA_MAX_MODES * sizeof(*card->modes), tags);
    if (!card->modes) {
        return false;
    }

    detailedModes(card, &directory, base, 54);
    for (unsigned block = 1; block <= base[126] && block < card->edid_size / 128; ++block) {
        extensionModes(card, &directory, base + block * 128);
    }
    // Append these last to preserve existing display IDs and detailed timings.
    standardModes(card, &directory, base);
    for (unsigned i = 0; i < card->count; ++i) {
        buildResolution(&card->modes[i], card->info, firstID + i * 0x10000);
    }

    return card->count != 0;
}
