/* SPDX-License-Identifier: MPL-2.0 */
/* Compile facing.nvgp with gm206glslc ES300 vertex.glsl fragment.glsl empty.txt facing.nvgp.
 * vertex.glsl:
 *   #version 300 es
 *   layout(location=0) in vec4 pos; void main() { gl_Position = pos; }
 * fragment.glsl:
 *   #version 300 es
 *   precision highp float; out vec4 result;
 *   void main() { result = gl_FrontFacing ? vec4(0,1,0,1) : vec4(1,0,0,1); }
 * Run PublicRaster facing.nvgp on the GM206 Workbench screen.
 */
#include <nvidia/programmable.h>
#include <boardinfo.h>
#include <proto/exec.h>
#include <proto/intuition.h>
#include <proto/Picasso96.h>
#include <stdio.h>
#include <string.h>

struct Library* P96Base;

enum { Width = 64, Height = 32, Page = 4096, Pixels = Width * Height };
enum { Front = 0x404, Back = 0x405, Both = 0x408, CW = 0x900, CCW = 0x901 };
static UBYTE shader[4096];
static UWORD coverage[Pixels];
static UWORD large_indices[98304];

static const FLOAT xyz[][4] = {
    {-1,-1,0,1}, {-.0625f,-1,0,1}, {-.53125f,1,0,1},
    {.0625f,-1,0,1}, {.53125f,1,0,1}, {1,-1,0,1}
};

static BOOL testBatch(struct Library* card, struct BoardInfo* board, unsigned size)
{
    APTR storage = board->AllocCardMem(board, 7 * Page, FALSE, FALSE, 0, NULL, RGBFB_NONE);
    if (!storage) {
        return FALSE;
    }

    UBYTE* base = (UBYTE*)(((ULONG)storage + Page - 1) & ~(Page - 1UL));
    UWORD* linear = (UWORD*)(base + Page);
    struct RenderInfo ri = {.Memory = linear, .BytesPerRow = Width * 2, .RGBFormat = RGBFB_R5G6B5PC};
    struct NvidiaProgramHandle* prog = nvidiaCreateProgram(card, &ri, shader, size);
    struct NvidiaBatchFence latest = {0};
    unsigned wrong = 0, guard = 0;
    BOOL ok = FALSE;

    struct G84RenderState state = {
        .target = {.surface = &ri, .width = Width, .height = Height, .scissor_width = Width,
            .scissor_height = Height, .scale = {32,-16,.5f}, .translate = {32,16,.5f}},
        .color = base + 3 * Page, .color_mask = 15
    };
    struct G84RenderCommand clear = {.state = &state, .operation = NVIDIA_RENDER_CLEAR, .clear_channels = 15};
    struct G84RenderCommand store = {.state = &state, .operation = NVIDIA_RENDER_STORE};
    struct NvidiaProgramDraw primitive = {.state = &state, .program = prog, .attributes = &xyz[0][0],
        .vertices = 6, .slots = 1, .primitive = 4};
    struct NvidiaStreamBatchDraw draws[2] = {{{.draw = &primitive}, NULL}, {{.draw = &primitive}, NULL}};
    struct NvidiaRasterState rs = {.size = sizeof(rs)};
    const struct NvidiaRasterState* raster[] = {&rs, &rs};
    const unsigned modes[] = {0, Back, Front, Both};

    if (!prog) {
        goto finished;
    }
    for (unsigned i = 0; i < 6; ++i) {
        large_indices[i] = i;
    }
    for (unsigned y = 0; y < 2; ++y) {
        state.target.scale[1] = y ? 16 : -16;
        for (unsigned j = 0; j < 12; ++j) {
            // Eight raster states, then two oversized indexed draws interleaved with normal draws.
            BOOL large = j == 8 || j == 10;
            rs.front_face = j == 10 || (j < 8 && (j & 4)) ? CW : CCW;
            rs.cull_face = j < 8 ? modes[j % 4] : j == 8 ? Back : j == 10 ? Front : 0;
            memset(base, 0xa5, 5 * Page);
            if (!nvidiaRender(card, &clear)) {
                goto finished;
            }
            draws[0].command.indices = large ? large_indices : NULL;
            draws[0].command.index_count = large ? sizeof(large_indices) / sizeof(*large_indices) : 0;

            if (large) {
                if (nvidiaQueueRasterBatch(card, draws, 1, raster, &latest) != NVIDIA_QUEUE_REJECTED ||
                    nvidiaQueueRasterBatch(card, draws, 1, raster, NULL) != NVIDIA_BATCH_COMPLETE) {
                    goto finished;
                }
            } else {
                struct NvidiaRasterState invalid = rs;
                invalid.size = sizeof(invalid) - 1;
                raster[1] = &invalid;
                if (nvidiaQueueRasterBatch(card, draws, 2, raster, &latest) != NVIDIA_QUEUE_REJECTED ||
                    !nvidiaRender(card, &store)) {
                    goto finished;
                }
                for (unsigned i = 0; i < Pixels; ++i) {
                    wrong += linear[i] != 0;
                }
                raster[1] = &rs;
                if (nvidiaQueueRasterBatch(card, draws, 1, raster, &latest) != NVIDIA_QUEUE_ACCEPTED ||
                    nvidiaWaitBatchFence(card, &latest) != NVIDIA_FENCE_COMPLETE) {
                    goto finished;
                }
            }

            if (!nvidiaRender(card, &store)) {
                goto finished;
            }
            unsigned red = 0, green = 0;
            for (unsigned i = 0; i < Pixels; ++i) {
                UWORD pixel = __builtin_bswap16(linear[i]);
                if (!j) {
                    coverage[i] = !!pixel;
                }
                BOOL left = i % Width < Width / 2;
                BOOL front = left == (rs.front_face == CCW);
                BOOL culled = rs.cull_face == Both || rs.cull_face == (front ? Front : Back);
                UWORD expected = coverage[i] && !culled ? (front ? 0x07e0 : 0xf800) : 0;
                red += pixel == 0xf800;
                green += pixel == 0x07e0;
                wrong += pixel != expected;
            }
            if (!j && (!red || !green || !coverage[16 * Width + 16] || !coverage[16 * Width + 48])) {
                ++wrong;
            }
            for (unsigned k = 0; k < 5; k += 2) {
                for (unsigned i = 0; i < Page; ++i) {
                    guard += base[k * Page + i] != 0xa5;
                }
            }
            printf("viewport %u case %u red %u green %u errors %u guard errors %u\n", y, j, red, green, wrong, guard);
        }
    }
    ok = !wrong && !guard;

finished:
    if (latest.board) {
        nvidiaWaitBatchFence(card, &latest);
    }
    nvidiaDeleteProgram(card, prog);
    board->FreeCardMem(board, storage);
    return ok;
}

int main(int argc, char** argv)
{
    if (argc != 2) {
        return 20;
    }
    FILE* file = fopen(argv[1], "rb");
    if (!file) {
        return 20;
    }
    unsigned size = fread(shader, 1, sizeof(shader), file);
    BOOL loaded = size && feof(file) && !ferror(file);
    fclose(file);
    if (!loaded) {
        return 20;
    }

    struct Library* card = OpenLibrary("nvidia.card", 1);
    P96Base = OpenLibrary("Picasso96API.library", 2);
    struct Screen* screen = LockPubScreen(NULL);
    BOOL ok = FALSE;

    if (screen && P96Base && nvidiaHasRasterInterface(card)) {
        struct RenderInfo front = {0};
        struct BitMap* bitmap = screen->RastPort.BitMap;
        LONG lock = p96LockBitMap(bitmap, (UBYTE*)&front, sizeof(front));
        if (lock) {
            struct BoardInfo* board = nvidiaDrawingBoard(card, &front);
            p96UnlockBitMap(bitmap, lock);
            if (board) {
                ok = testBatch(card, board, size);
            }
        }
    }
    if (screen) {
        UnlockPubScreen(NULL, screen);
    }
    if (P96Base) {
        CloseLibrary(P96Base);
    }
    if (card) {
        CloseLibrary(card);
    }
    return ok ? 0 : 20;
}
