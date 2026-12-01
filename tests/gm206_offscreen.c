/* SPDX-License-Identifier: MPL-2.0 */
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/Picasso96.h>
#include <stdio.h>
#include <string.h>

struct Library* P96Base;

enum { WIDTH = 251, HEIGHT = 149, DX = 18, DY = 12, OFFSCREEN_Y = 1080 };

// Populate every byte, including pitch padding, with a reproducible pattern.
static UBYTE sample(unsigned byte, unsigned line)
{
    return (byte * 191u + (line ^ byte) * 29u + (byte >> 3) * line) & 255;
}

static int exercise(struct BitMap* bitmap, unsigned cpp, int dx, int dy, BOOL fill)
{
    unsigned width = WIDTH - DX;
    unsigned height = HEIGHT - DY;
    unsigned sx = dx < 0 ? DX : 0;
    unsigned sy = dy < 0 ? DY : 0;
    unsigned tx = sx + dx;
    unsigned ty = sy + dy;
    struct RenderInfo ri;
    LONG lock = p96LockBitMap(bitmap, (UBYTE*)&ri, sizeof(ri));
    if (!lock) {
        printf("Could not lock bitmap for delta %d,%d\n", dx, dy);
        return 20;
    }
    if (!p96GetBitMapAttr(bitmap, P96BMA_ISONBOARD) || ri.BytesPerRow < (int)(WIDTH * cpp + 8)) {
        printf("Bitmap residency %lu, pitch %d; minimum pitch %u\n",
            p96GetBitMapAttr(bitmap, P96BMA_ISONBOARD), ri.BytesPerRow, WIDTH * cpp);
        p96UnlockBitMap(bitmap, lock);
        return 20;
    }
    UBYTE bytes[WIDTH * 4 + 8];
    UBYTE* pixels = (UBYTE*)ri.Memory + OFFSCREEN_Y * ri.BytesPerRow;
    unsigned line_bytes = WIDTH * cpp + 8;
    for (unsigned y = 0; y < HEIGHT; ++y) {
        for (unsigned i = 0; i < line_bytes; ++i) {
            bytes[i] = sample(i, y);
        }
        CopyMem(bytes, pixels + y * ri.BytesPerRow, line_bytes);
    }
    p96UnlockBitMap(bitmap, lock);

    struct RastPort rp;
    InitRastPort(&rp);
    rp.BitMap = bitmap;
    if (fill) {
        p96RectFill(&rp, tx, OFFSCREEN_Y + ty, tx + width - 1, OFFSCREEN_Y + ty + height - 1, 0x18a858);
    } else {
        ClipBlit(&rp, sx, OFFSCREEN_Y + sy, &rp, tx, OFFSCREEN_Y + ty, width, height, 0xc0);
    }
    WaitBlit();

    lock = p96LockBitMap(bitmap, (UBYTE*)&ri, sizeof(ri));
    if (!lock) {
        printf("Could not lock bitmap for delta %d,%d\n", dx, dy);
        return 20;
    }
    pixels = (UBYTE*)ri.Memory + OFFSCREEN_Y * ri.BytesPerRow;
    int result = 0;
    for (unsigned y = 0; y < HEIGHT && !result; ++y) {
        CopyMem(pixels + y * ri.BytesPerRow, bytes, line_bytes);
        for (unsigned i = 0; i < line_bytes; ++i) {
            unsigned pixel = i / cpp;
            UBYTE expected = sample(i, y);
            if (pixel >= tx && pixel < tx + width && y >= ty && y < ty + height) {
                if (fill) {
                    // RGB565 little-endian: 0x1d4b = 3 red, 42 green, 11 blue.
                    const UBYTE pixel_bytes[] = {0x4b, 0x1d};
                    expected = pixel_bytes[i & 1];
                } else {
                    expected = sample(i - dx * (int)cpp, y - dy);
                }
            }
            if (bytes[i] != expected) {
                printf("Mismatch at row %u byte %u for delta %d,%d\n", y, i, dx, dy);
                result = 10;
                break;
            }
        }
    }
    p96UnlockBitMap(bitmap, lock);
    return result;
}

int main(int argc, char** argv)
{
    BOOL fill = argc == 2 && !strcmp(argv[1], "FILL");
    if (argc != 1 && !fill) {
        puts("Usage: OffscreenCopy [FILL]");
        return 20;
    }
    int result = 20;
    P96Base = OpenLibrary("Picasso96API.library", 2);
    if (!P96Base) {
        return result;
    }

    struct Screen* wb = LockPubScreen(NULL);
    if (wb) {
        ULONG id = GetVPModeID(&wb->ViewPort);
        const char* name = (const char*)p96GetModeIDAttr(id, P96IDA_BOARDNAME);
        printf("Workbench %08lx, board %s\n", id, name ? name : "unknown");
        if (p96GetModeIDAttr(id, P96IDA_ISP96) && name && !strcmp(name, "GTX 960")) {
            // P96 2.x keeps ordinary undisplayed friends in system memory.
            // Attach the test rows *below* this mode's physical scanout.
            struct TagItem tags[] = {
                {P96SA_DisplayID, id}, {P96SA_Width, 1920}, {P96SA_Height, OFFSCREEN_Y + HEIGHT},
                {P96SA_Depth, 16}, {P96SA_Title, (ULONG)"GTX 960 offscreen copy validation"}, {TAG_DONE, 0}
            };
            struct Screen* screen = p96OpenScreenTagList(tags);
            if (screen) {
                ScreenToFront(screen);
                struct BitMap* bm = screen->RastPort.BitMap;
                ULONG cpp = p96GetBitMapAttr(bm, P96BMA_BYTESPERPIXEL);
                ULONG height = p96GetBitMapAttr(bm, P96BMA_HEIGHT);
                printf("Viewport %ld, bitmap height %lu, format %lu, cpp %lu, VRAM %lu\n",
                    p96GetModeIDAttr(id, P96IDA_HEIGHT), height, p96GetBitMapAttr(bm, P96BMA_RGBFORMAT),
                    cpp, p96GetBitMapAttr(bm, P96BMA_ISONBOARD));
                if (p96GetModeIDAttr(id, P96IDA_HEIGHT) == OFFSCREEN_Y &&
                    height >= OFFSCREEN_Y + HEIGHT && (cpp == 2 || cpp == 4)) {
                    result = 0;
                    if (fill) {
                        if (p96GetBitMapAttr(bm, P96BMA_RGBFORMAT) == RGBFB_R5G6B5PC && cpp == 2) {
                            result = exercise(bm, cpp, 5, 3, TRUE);
                        } else {
                            puts("Fill verification requires RGB565PC");
                            result = 20;
                        }
                    } else {
                        for (int y = -1; y <= 1 && !result; ++y) {
                            for (int x = -1; x <= 1 && !result; ++x) {
                                if (x || y) {
                                    result = exercise(bm, cpp, x * DX, y * DY, FALSE);
                                }
                            }
                        }
                    }
                }
                p96CloseScreen(screen);
            } else {
                puts("p96OpenScreenTagList with offscreen rows failed");
            }
        }
        UnlockPubScreen(NULL, wb);
    }
    printf("GTX 960 P96 offscreen %s and guard bytes: %s (%d)\n",
        fill ? "fill" : "overlap", result ? "failed" : "passed", result);
    CloseLibrary(P96Base);
    return result;
}
