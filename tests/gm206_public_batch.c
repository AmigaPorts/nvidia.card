/* SPDX-License-Identifier: MPL-2.0 */
/* Run PublicBatch program.nvgp on the GM206 Workbench screen. Compile with
 * gm206glslc ES300 vertex.glsl fragment.glsl empty-bindings.txt program.nvgp.
 *
 * vertex.glsl:
 *   #version 300 es
 *   layout(location=0) in vec4 pos; uniform vec4 shift;
 *   void main() { gl_Position = pos + shift; }
 *
 * fragment.glsl:
 *   #version 300 es
 *   precision highp float; uniform sampler2D tex; uniform vec4 tint;
 *   out vec4 result; void main() { result = texture(tex,vec2(0.5)) * tint; }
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
static UBYTE shader[4096];
static UWORD reference[Pixels], reference_depth[Pixels];

static BOOL testBatch(struct Library* card, struct BoardInfo* board, unsigned size)
{
    APTR storage = board->AllocCardMem(board, Page * 9, FALSE, FALSE, 0, NULL, RGBFB_NONE);
    if (!storage) {
        return FALSE;
    }

    UBYTE* base = (UBYTE*)(((ULONG)storage + Page - 1) & ~(Page - 1UL));
    UWORD* linear = (UWORD*)(base + Page);
    UWORD* depth = (UWORD*)(base + 5 * Page);
    struct RenderInfo ri = {.Memory = linear, .BytesPerRow = Width * 2, .RGBFormat = RGBFB_R5G6B5PC};
    struct NvidiaProgramHandle* programs[2] = {NULL, NULL};
    struct NvidiaVertexStream* stream = NULL;
    BOOL ok = FALSE;

    for (unsigned i = 0; i < 2; ++i) {
        programs[i] = nvidiaCreateProgram(card, &ri, shader, size);
        if (!programs[i]) {
            goto finished;
        }
    }

    struct G84RenderState state = {
        .target = {.surface = &ri, .width = Width, .height = Height, .scissor_width = Width,
            .scissor_height = Height, .scale = {32, 16, .5f}, .translate = {32, 16, .5f}},
        .color = base + 3 * Page, .depth = depth, .depth_bits = 16, .depth_func = 0x0203,
        .depth_write = 1, .color_mask = 15
    };
    const struct G84RenderCommand clear = {.state = &state, .operation = NVIDIA_RENDER_CLEAR,
        .clear_channels = 15, .clear_depth = 1, .depth_value = 1.f};
    const struct G84RenderCommand store = {.state = &state, .operation = NVIDIA_RENDER_STORE};
    static const FLOAT quad[][4] = {{-1,-1,0,1}, {1,-1,0,1}, {1,1,0,1}, {-1,1,0,1}};
    static const UWORD idx[] = {0, 1, 2, 0, 2, 3};
    static const UWORD invalid[] = {0, 1, 2, 0, 2, 4};
    FLOAT flat[6][4];
    for (unsigned i = 0; i < 6; ++i) {
        memcpy(flat[i], quad[idx[i]], sizeof(flat[i]));
    }

    static const FLOAT shifts[3][4] = {{0}, {1,0,0,0}, {1.5f,0,0,0}};
    static const FLOAT tints[3][4] = {{1,0,0,1}, {1,1,1,1}, {0,0,1,1}};
    struct NvidiaSampler2D tex[3];
    struct NvidiaProgramSamplers samplers[3];
    struct NvidiaProgramDraw draws[3];
    struct NvidiaProgramBatchDraw batch[3];
    UBYTE* images = base + 7 * Page;

    for (unsigned i = 0; i < 3; ++i) {
        UBYTE* p = images + 512 * i;
        p[0] = p[2] = i == 1 ? 0 : 255;
        p[1] = p[3] = 255;

        tex[i] = (struct NvidiaSampler2D){.rgba = p, .pitch = 32, .width = 1, .height = 1,
            .wrap_s = 0x812f, .wrap_t = 0x812f, .min_filter = 0x2600, .mag_filter = 0x2600};
        samplers[i] = (struct NvidiaProgramSamplers){.fragment = &tex[i], .fragment_count = 1};
        draws[i] = (struct NvidiaProgramDraw){.state = &state, .program = programs[i & 1],
            .attributes = &flat[0][0], .vertices = 6, .slots = 1, .primitive = 4,
            .vertex_uniforms = (const ULONG*)shifts[i], .vertex_uniform_bytes = 16,
            .fragment_uniforms = (const ULONG*)tints[i], .fragment_uniform_bytes = 16};
        batch[i] = (struct NvidiaProgramBatchDraw){.draw = &draws[i], .samplers = &samplers[i]};
    }

    unsigned runs = 4;
    if (nvidiaHasVertexStreamInterface(card)) {
        stream = nvidiaCreateVertexStream(card, &ri, &quad[0][0], 4);
        if (!stream) {
            goto finished;
        }
        runs = nvidiaHasAsyncInterface(card) ? 6 : 5;
    }

    for (unsigned run = 0; run < runs; ++run) {
        for (unsigned i = 0; i < 7 * Page; ++i) {
            base[i] = 0xa5;
        }
        if (!nvidiaRender(card, &clear)) {
            goto finished;
        }

        LONG result = NVIDIA_BATCH_COMPLETE;
        if (!run) {
            for (unsigned i = 0; i < 3; ++i) {
                if (!nvidiaDrawSampledProgram(card, &draws[i], &samplers[i])) {
                    goto finished;
                }
            }
        } else {
            draws[1].attributes = &quad[0][0];
            draws[1].vertices = 4;
            batch[1].indices = run == 1 ? invalid : idx;
            batch[1].index_count = 6;
            if (run == 2) {
                tex[2].rgba = state.color;
            }
            if (run < 4) {
                result = nvidiaDrawProgramBatch(card, batch, 3);
            } else {
                struct NvidiaVertexInput position = {.stream = stream};
                struct NvidiaStreamBatchDraw commands[3];
                for (unsigned i = 0; i < 3; ++i) {
                    commands[i] = (struct NvidiaStreamBatchDraw){.command = batch[i]};
                }
                draws[1].attributes = NULL;
                commands[1].inputs = &position;

                if (run == 4) {
                    result = nvidiaDrawStreamBatch(card, commands, 3);
                } else {
                    struct NvidiaBatchFence fence;
                    if (nvidiaQueueStreamBatch(card, commands, 3, &fence) != NVIDIA_QUEUE_ACCEPTED ||
                        nvidiaWaitBatchFence(card, &fence) != NVIDIA_FENCE_COMPLETE ||
                        nvidiaPollBatchFence(card, &fence) != NVIDIA_FENCE_COMPLETE) {
                        goto finished;
                    }
                }
            }
            tex[2].rgba = images + 1024;
        }

        if (!nvidiaRender(card, &store)) {
            goto finished;
        }
        BOOL rejected = run == 1 || run == 2;
        unsigned errors = 0;
        unsigned guard_errors = 0;
        for (unsigned i = 0; i < Pixels; ++i) {
            unsigned x = i % Width;
            UWORD expected = rejected ? 0 : x < 32 ? 0xf800 : x < 48 ? 0x07e0 : 0x001f;
            errors += __builtin_bswap16(linear[i]) != expected;
            if (!run) {
                reference[i] = linear[i];
                reference_depth[i] = depth[i];
            } else if (!rejected) {
                errors += linear[i] != reference[i] || depth[i] != reference_depth[i];
            }
        }
        for (unsigned i = 0; i < 7 * Page; ++i) {
            if ((i / Page) % 2 == 0) {
                guard_errors += base[i] != 0xa5;
            }
        }
        printf("case %u status %ld errors %u guard errors %u\n", run, result, errors, guard_errors);
        fflush(stdout);
        if (result != (rejected ? NVIDIA_BATCH_REJECTED : NVIDIA_BATCH_COMPLETE) || errors || guard_errors) {
            goto finished;
        }
    }
    ok = TRUE;

finished:
    nvidiaDeleteVertexStream(card, stream);
    for (unsigned i = 0; i < 2; ++i) {
        nvidiaDeleteProgram(card, programs[i]);
    }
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

    if (screen && P96Base && nvidiaHasBatchInterface(card)) {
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
