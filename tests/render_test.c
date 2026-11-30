/* SPDX-License-Identifier: MPL-2.0 */
/* Run on AmigaOS with an NVIDIA Workbench screen; all draws stay offscreen. */
#include <exec/memory.h>
#include <intuition/screens.h>
#include <boardinfo.h>
#include <proto/exec.h>
#include <proto/intuition.h>
#include <proto/Picasso96.h>
#include <nvidia/draw.h>
#include <stdio.h>
#include <stdlib.h>

struct Library* P96Base;
enum { WIDTH = 64, HEIGHT = 48 };

static BOOL checkSurface(struct Library* driver, struct BoardInfo* board, struct RenderInfo* surface)
{
    /* The leftmost vertex is outside the clip volume. */
    struct G84ClipVertex vertices[] = {
        { -2, 1, 0, 1, 0xff0000ff }, { 0, 2, 0, 2, 0xff0000ff }, { 0, -3, 0, 3, 0xff0000ff }
    };
    struct G84DrawTarget target = {
        .surface = surface, .width = WIDTH, .height = HEIGHT,
        .scale = { WIDTH / 2, -HEIGHT / 2, 0.5f }, .translate = { WIDTH / 2, HEIGHT / 2, 0.5f },
        .scissor_x = 2, .scissor_y = 4, .scissor_width = WIDTH - 4, .scissor_height = HEIGHT - 8
    };

    board->FillRect(board, surface, 0, 0, WIDTH, HEIGHT, 0, 255, surface->RGBFormat);
    if (nvidiaDrawTriangles(driver, &target, vertices, 2) || !nvidiaDrawTriangles(driver, &target, vertices, 3)) {
        return FALSE;
    }

    unsigned errors = 0;
    for (unsigned y = 0; y < HEIGHT; ++y) {
        for (unsigned x = 0; x < WIDTH; ++x) {
            BOOL covered = x >= 2 && x < WIDTH / 2 && y >= 4 && y < HEIGHT - 4 &&
                (2 * x + WIDTH + 1) * HEIGHT > (2 * y + 1) * WIDTH;

            UBYTE* row = (UBYTE*)surface->Memory + y * surface->BytesPerRow;
            if (surface->RGBFormat == RGBFB_R5G6B5PC) {
                UWORD pixel = __builtin_bswap16(((UWORD*)row)[x]);
                errors += pixel != (covered ? 0xf800 : 0);
            } else {
                ULONG pixel = __builtin_bswap32(((ULONG*)row)[x]);
                errors += pixel != (covered ? 0xffff0000UL : 0);
            }
        }
    }

    printf("G84 clip, perspective, scissor and color, format %u: %u of %u pixel mismatches\n",
        (unsigned)surface->RGBFormat, errors, WIDTH * HEIGHT);
    return !errors;
}

static BOOL runChecks(struct Library* driver, struct Screen* screen)
{
    struct RenderInfo front = {0};
    LONG lock = p96LockBitMap(screen->RastPort.BitMap, (UBYTE*)&front, sizeof(front));
    if (!lock) {
        return FALSE;
    }

    struct BoardInfo* board = nvidiaDrawingBoard(driver, &front);
    p96UnlockBitMap(screen->RastPort.BitMap, lock);
    if (!board) {
        return FALSE;
    }

    const ULONG bytes = WIDTH * HEIGHT * 4;
    UBYTE* allocation = board->AllocCardMem(board, bytes + 255, FALSE, FALSE, 0, NULL, RGBFB_NONE);
    if (!allocation) {
        return FALSE;
    }

    struct RenderInfo surface = {
        .Memory = (APTR)(((ULONG)allocation + 255) & ~255UL), .BytesPerRow = WIDTH * 2, .RGBFormat = RGBFB_R5G6B5PC
    };
    BOOL narrow = checkSurface(driver, board, &surface);
    surface.BytesPerRow = WIDTH * 4;
    surface.RGBFormat = RGBFB_B8G8R8A8;
    BOOL wide = checkSurface(driver, board, &surface);

    board->FreeCardMem(board, allocation);
    return narrow && wide;
}

int main(void)
{
    struct Library* driver = OpenLibrary("nvidia.card", 1);
    P96Base = OpenLibrary("Picasso96API.library", 2);
    struct Screen* screen = LockPubScreen("Workbench");
    BOOL passed = nvidiaHasDrawingInterface(driver) && P96Base && screen && runChecks(driver, screen);

    if (screen) {
        UnlockPubScreen(NULL, screen);
    }
    if (P96Base) {
        CloseLibrary(P96Base);
    }
    if (driver) {
        CloseLibrary(driver);
    }
    return passed ? 0 : 20;
}
