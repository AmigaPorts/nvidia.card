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

static BOOL checkRenderPass(struct Library* driver, struct BoardInfo* board, struct RenderInfo* linear)
{
    enum { PLANE = WIDTH * HEIGHT * 4 };
    UBYTE* memory = board->AllocCardMem(board, 2 * PLANE + 8192, FALSE, FALSE, 0, NULL, RGBFB_NONE);
    if (!memory) {
        return FALSE;
    }
    UBYTE* color = (UBYTE*)(((ULONG)memory + 4095) & ~4095UL);
    UBYTE* depth = color + PLANE;
    UBYTE* texture = depth + PLANE;
    struct G84RenderState state = {
        .target = { .surface = linear, .width = WIDTH, .height = HEIGHT, .scissor_width = WIDTH, .scissor_height = HEIGHT,
            .scale = { WIDTH * 0.5f, HEIGHT * -0.5f, 0.5f }, .translate = { WIDTH * 0.5f, HEIGHT * 0.5f, 0.5f } },
        .color = color, .depth = depth, .depth_bits = 32, .depth_func = 0x201, .depth_write = 1, .color_mask = 15
    };
    struct G84ClipVertex vertices[] = {
        { -1, -1, 0, 1, 0xff0000ff }, { 3, -1, 0, 1, 0xff0000ff }, { -1, 3, 0, 1, 0xff0000ff }
    };
    struct G84RenderCommand command = { .state = &state, .operation = NVIDIA_RENDER_CLEAR,
        .clear_depth = 1, .clear_channels = 15, .depth_value = 1, .color_value = { 0, 0, 0, 1 } };
    BOOL ok = nvidiaRender(driver, &command);
    command.vertices = vertices;
    command.count = 3;
    command.operation = NVIDIA_RENDER_DRAW;
    ok = ok && nvidiaRender(driver, &command);
    for (unsigned i = 0; i < 3; ++i) {
        vertices[i].z = 0.5f;
        vertices[i].rgba = 0xff00ff00;
    }
    ok = ok && nvidiaRender(driver, &command);
    command.operation = NVIDIA_RENDER_STORE;
    ok = ok && nvidiaRender(driver, &command);
    unsigned red = 0, green = 0;
    for (unsigned y = 0; ok && y < HEIGHT; ++y) {
        const ULONG* line = (const ULONG*)((UBYTE*)linear->Memory + y * linear->BytesPerRow);
        for (unsigned x = 0; x < WIDTH; ++x) {
            ULONG pixel = __builtin_bswap32(line[x]);
            red += pixel == 0xffff0000;
            green += pixel == 0xff00ff00;
        }
    }
    printf("Tiled color/depth: red %u, occluded green %u, submitted %d\n", red, green, ok);
    ok = ok && red == WIDTH * HEIGHT && green == 0;
    if (ok) {
        /* Asymmetric channels catch channel swaps; sample different texels
         * at the left and right half to verify normalized UV interpolation. */
        texture[0] = 0; texture[1] = 255; texture[2] = 0; texture[3] = 255;
        texture[4] = 0; texture[5] = 0; texture[6] = 255; texture[7] = 255;
        state.depth_func = 0; state.depth_write = 0;
        state.textures[0] = (struct G84TextureView){ .rgba = texture, .pitch = 64, .width = 2, .height = 1, .clamp_s = 1, .clamp_t = 1 };
        for (unsigned i = 0; i < 3; ++i) {
            vertices[i].rgba = 0xffffffff;
        }
        const struct G84TextureCoordinates uv[] = { { 0,0,0,0 }, { 2,0,0,0 }, { 0,2,0,0 } };
        command.coordinates = uv;
        unsigned errors = 0;
        for (unsigned pass = 0; ok && pass < 2; ++pass) {
            /* Change the texels without rebinding their descriptor. */
            texture[0] = pass ? 255 : 0;
            texture[1] = pass ? 0 : 255;
            ULONG left = pass ? 0xffff0000 : 0xff00ff00;

            command.operation = NVIDIA_RENDER_DRAW;
            ok = nvidiaRender(driver, &command);
            command.operation = NVIDIA_RENDER_STORE;
            ok = ok && nvidiaRender(driver, &command);

            errors = 0;
            for (unsigned y = 0; y < HEIGHT; ++y) {
                const ULONG* line = (const ULONG*)((UBYTE*)linear->Memory + y * linear->BytesPerRow);
                for (unsigned x = 0; x < WIDTH; ++x) {
                    errors += __builtin_bswap32(line[x]) != (x < WIDTH / 2 ? left : 0xff0000ff);
                }
            }
            printf("%s: %u of %u pixel mismatches, submitted %d\n",
                pass ? "Updated texture contents" : "Normalized RGBA8 texture", errors, WIDTH * HEIGHT, ok);
            ok = ok && !errors;
        }
        texture[0] = 0;
        texture[1] = 255;
    }
    if (ok) {
        /* Modulate the first texture by a second, constant pale magenta one. */
        UBYTE* detail = texture + 256;
        detail[0] = 255;
        detail[1] = 128;
        detail[2] = 255;
        detail[3] = 255;
        state.textures[1] = (struct G84TextureView){ .rgba = detail, .pitch = 64, .width = 1, .height = 1 };
        const struct G84TextureCoordinates coordinates[] = { {0, 0, 0, 0}, {2, 0, 0, 0}, {0, 2, 0, 0} };
        command.coordinates = coordinates;
        command.operation = NVIDIA_RENDER_DRAW;
        ok = nvidiaRender(driver, &command);
        command.operation = NVIDIA_RENDER_STORE;
        ok = ok && nvidiaRender(driver, &command);
        unsigned errors = 0;
        for (unsigned y = 0; y < HEIGHT; ++y) {
            const ULONG* line = (const ULONG*)((UBYTE*)linear->Memory + y * linear->BytesPerRow);
            for (unsigned x = 0; x < WIDTH; ++x) {
                errors += __builtin_bswap32(line[x]) != (x < WIDTH / 2 ? 0xff008000 : 0xff0000ff);
            }
        }
        printf("Multitexture modulation: %u of %u pixel mismatches, submitted %d\n", errors, WIDTH * HEIGHT, ok);
        ok = ok && !errors;
    }
    if (ok) {
        state.textures[0] = state.textures[1] = (struct G84TextureView){0};
        command.coordinates = NULL;
        for (unsigned i = 0; i < 3; ++i) {
            vertices[i].rgba = 0x800000ff;
        }
        state.blend = 1;
        state.equation_rgb = state.equation_alpha = 0x8006; /* GL_FUNC_ADD */
        state.src_rgb = 0x302; /* SRC_ALPHA */
        state.dst_rgb = 0x303; /* ONE_MINUS_SRC_ALPHA */
        state.dst_alpha = 1;
        command.operation = NVIDIA_RENDER_DRAW;
        ok = nvidiaRender(driver, &command);
        command.operation = NVIDIA_RENDER_STORE;
        ok = ok && nvidiaRender(driver, &command);
        unsigned errors = 0;
        for (unsigned y = 0; y < HEIGHT; ++y) {
            const ULONG* line = (const ULONG*)((UBYTE*)linear->Memory + y * linear->BytesPerRow);
            for (unsigned x = 0; x < WIDTH; ++x) {
                errors += __builtin_bswap32(line[x]) != (x < WIDTH / 2 ? 0xff804000 : 0xff80007f);
            }
        }
        printf("Separate RGBA blend: %u of %u pixel mismatches, submitted %d\n", errors, WIDTH * HEIGHT, ok);
        ok = ok && !errors;
    }
    board->FreeCardMem(board, memory);
    return ok;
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
    BOOL wide = checkSurface(driver, board, &surface) && checkRenderPass(driver, board, &surface);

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
