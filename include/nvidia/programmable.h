/* SPDX-License-Identifier: MPL-2.0 */
#ifndef NVIDIA_PROGRAMMABLE_H
#define NVIDIA_PROGRAMMABLE_H

#include <nvidia/draw.h>

/* Keep the card open throughout the lifetime of a shader program. */
struct NvidiaProgramHandle;

struct NvidiaProgramDraw {
    const struct G84RenderState* state;
    struct NvidiaProgramHandle* program;

    /* Native-endian CB0 words. Sizes match the linked per-stage reflection. */
    const ULONG* vertex_uniforms;
    const ULONG* fragment_uniforms;
    ULONG vertex_uniform_bytes;
    ULONG fragment_uniform_bytes;

    /* Tightly packed native-endian float4 values in reflected fetch-slot order. */
    const FLOAT* attributes;
    ULONG vertices;
    UWORD slots;
    UWORD primitive; /* GLES POINTS through TRIANGLE_FAN, inclusive. */
};

static inline BOOL nvidiaHasProgramInterface(const struct Library* card)
{
    return card && (card->lib_Version > 1 || (card->lib_Version == 1 && card->lib_Revision >= 3)) &&
        card->lib_NegSize >= 78;
}

/* Return the GPU compiler target for the board that owns this P96 allocation. */
static inline ULONG nvidiaProgramTarget(struct Library* card, const struct RenderInfo* surface)
{
    return nvidiaHasProgramInterface(card) ?
        LP1(0x3c, ULONG, ProgramTarget, const struct RenderInfo*, surface, a0, , card) : 0;
}

/* The linked image and input surface can be released after this call returns. */
static inline struct NvidiaProgramHandle* nvidiaCreateProgram(struct Library* card,
    const struct RenderInfo* surface, const void* image, ULONG bytes)
{
    return nvidiaHasProgramInterface(card) ?
        LP3(0x42, struct NvidiaProgramHandle*, CreateProgram, const struct RenderInfo*, surface, a0,
            const void*, image, a1, ULONG, bytes, d0, , card) : (struct NvidiaProgramHandle*)0;
}

static inline void nvidiaDeleteProgram(struct Library* card, struct NvidiaProgramHandle* program)
{
    if (program && nvidiaHasProgramInterface(card)) {
        LP1NR(0x48, DeleteProgram, struct NvidiaProgramHandle*, program, a0, , card);
    }
}

/* All inputs may be reused after the synchronous draw returns. */
static inline BOOL nvidiaDrawProgram(struct Library* card, const struct NvidiaProgramDraw* draw)
{
    return nvidiaHasProgramInterface(card) &&
        LP1(0x4e, BOOL, DrawProgram, const struct NvidiaProgramDraw*, draw, a0, , card);
}

/* RGBA8 bytes in card memory. Wrap and filter fields use public GL enums. */
struct NvidiaSampler2D {
    APTR rgba;
    ULONG pitch;
    UWORD width, height;
    UWORD wrap_s, wrap_t, min_filter, mag_filter;
};

/* Each stage's dense array follows its own sampler indices in the linked image. */
struct NvidiaProgramSamplers {
    const struct NvidiaSampler2D* vertex;
    const struct NvidiaSampler2D* fragment;
    UWORD vertex_count, fragment_count;
};

static inline BOOL nvidiaHasSamplerInterface(const struct Library* card)
{
    return card && (card->lib_Version > 1 || (card->lib_Version == 1 && card->lib_Revision >= 4)) &&
        card->lib_NegSize >= 84;
}

static inline BOOL nvidiaDrawSampledProgram(struct Library* card, const struct NvidiaProgramDraw* draw,
    const struct NvidiaProgramSamplers* samplers)
{
    return nvidiaHasSamplerInterface(card) &&
        LP2(0x54, BOOL, DrawSampledProgram, const struct NvidiaProgramDraw*, draw, a0,
            const struct NvidiaProgramSamplers*, samplers, a1, , card);
}

/* Packed Z24S8 uses four bytes per texel and G84RenderState.depth_bits = 24.
 * Front-face winding and stencil operations use GL enums; masks are eight bits.
 * clear selects the stencil plane independently of the color and depth planes. */
struct NvidiaStencilFace {
    UWORD function, stencil_fail, depth_fail, pass;
    UBYTE reference, read_mask, write_mask;
};

struct NvidiaStencilState {
    struct NvidiaStencilFace front, back;
    UWORD front_face;
    UBYTE enabled, clear, clear_value;
};

static inline BOOL nvidiaHasStencilInterface(const struct Library* card)
{
    return card && (card->lib_Version > 1 || (card->lib_Version == 1 && card->lib_Revision >= 5)) &&
        card->lib_NegSize >= 96;
}

static inline BOOL nvidiaDrawStencilProgram(struct Library* card, const struct NvidiaProgramDraw* draw,
    const struct NvidiaProgramSamplers* samplers, const struct NvidiaStencilState* stencil)
{
    return nvidiaHasStencilInterface(card) &&
        LP3(0x5a, BOOL, DrawStencilProgram, const struct NvidiaProgramDraw*, draw, a0,
            const struct NvidiaProgramSamplers*, samplers, a1, const struct NvidiaStencilState*, stencil, a2, , card);
}

static inline BOOL nvidiaRenderStencil(struct Library* card, const struct G84RenderCommand* command,
    const struct NvidiaStencilState* stencil)
{
    return nvidiaHasStencilInterface(card) &&
        LP2(0x60, BOOL, RenderStencil, const struct G84RenderCommand*, command, a0,
            const struct NvidiaStencilState*, stencil, a1, , card);
}

/* A native RGBA8 mip chain. Use these fields in a mip-filtered sampler
 * after uploading each level. The producing card owns the chain and the
 * caller must keep the card open until the image is deleted. */
struct NvidiaMipImage {
    APTR rgba;
    ULONG pitch;
};

static inline BOOL nvidiaHasMipInterface(const struct Library* card)
{
    return card && (card->lib_Version > 1 || (card->lib_Version == 1 && card->lib_Revision >= 6)) &&
        card->lib_NegSize >= 114;
}

static inline const struct NvidiaMipImage* nvidiaCreateMipImage(struct Library* card, struct BoardInfo* board,
    UWORD width, UWORD height, UWORD levels)
{
    return nvidiaHasMipInterface(card) ?
        LP4(0x66, const struct NvidiaMipImage*, CreateMipImage, struct BoardInfo*, board, a0,
            UWORD, width, d0, UWORD, height, d1, UWORD, levels, d2, , card) : (const struct NvidiaMipImage*)0;
}

/* Source is pitch-linear RGBA8 in the same board's memory. The copy
 * engine has finished reading the level when the call returns. */
static inline BOOL nvidiaUploadMipLevel(struct Library* card, const struct NvidiaMipImage* image, UWORD level,
    const void* rgba, ULONG pitch)
{
    return nvidiaHasMipInterface(card) &&
        LP4(0x6c, BOOL, UploadMipLevel, const struct NvidiaMipImage*, image, a0, UWORD, level, d0,
            const void*, rgba, a1, ULONG, pitch, d1, , card);
}

static inline void nvidiaDeleteMipImage(struct Library* card, const struct NvidiaMipImage* image)
{
    if (image && nvidiaHasMipInterface(card)) {
        LP1NR(0x72, DeleteMipImage, const struct NvidiaMipImage*, image, a0, , card);
    }
}

/* Submit 1..NVIDIA_PROGRAM_BATCH_MAX draws to the same locked linear surface
 * and tiled color/depth attachments. Each draw retains its own state, shader
 * and samplers. Keep all referenced objects and memory valid until return.
 * Sampling a target attachment is rejected. Array draws use NULL/0 indices.
 * Indexed draws use native-endian UWORDs in [0, draw->vertices).
 * COMPLETE has finished in submission order. REJECTED issued no draws.
 * FAILED may have executed draws and must never be replayed. */
enum {
    NVIDIA_PROGRAM_BATCH_MAX = 8,
    NVIDIA_BATCH_FAILED = -1,
    NVIDIA_BATCH_REJECTED = 0,
    NVIDIA_BATCH_COMPLETE = 1
};

struct NvidiaProgramBatchDraw {
    const struct NvidiaProgramDraw* draw;
    const struct NvidiaProgramSamplers* samplers;
    const struct NvidiaStencilState* stencil;
    const UWORD* indices;
    ULONG index_count;
    LONG vertex_id_base; /* Added to the GPU vertex ID; does not change attribute fetches. */
};

static inline BOOL nvidiaHasBatchInterface(const struct Library* card)
{
    return card && (card->lib_Version > 1 || (card->lib_Version == 1 && card->lib_Revision >= 7)) &&
        card->lib_NegSize >= 120;
}

static inline LONG nvidiaDrawProgramBatch(struct Library* card, const struct NvidiaProgramBatchDraw* draws, ULONG count)
{
    return nvidiaHasBatchInterface(card) ?
        LP2(0x78, LONG, DrawProgramBatch, const struct NvidiaProgramBatchDraw*, draws, a0,
            ULONG, count, d0, , card) : NVIDIA_BATCH_REJECTED;
}

/* Immutable native-endian float4 rows, retained by this board until deleted.
 * A resident input starts at first and has data == NULL and stride == 0.
 * A CPU input has stream == NULL, first == 0, and a native float4 at data
 * for each row, spaced stride bytes apart. Zero stride supplies one value
 * for the whole draw. CPU inputs and all handles remain valid until return. */
struct NvidiaVertexStream;
struct NvidiaVertexInput {
    const struct NvidiaVertexStream* stream;
    const FLOAT* data;
    ULONG first;
    ULONG stride;
};

struct NvidiaStreamBatchDraw {
    struct NvidiaProgramBatchDraw command;
    /* One input per reflected slot, with command.draw->attributes == NULL.
     * NULL selects the existing interleaved draw representation. */
    const struct NvidiaVertexInput* inputs;
};

static inline BOOL nvidiaHasVertexStreamInterface(const struct Library* card)
{
    return card && (card->lib_Version > 1 || (card->lib_Version == 1 && card->lib_Revision >= 8)) &&
        card->lib_NegSize >= 138;
}

static inline struct NvidiaVertexStream* nvidiaCreateVertexStream(struct Library* card,
    const struct RenderInfo* surface, const FLOAT* attributes, ULONG rows)
{
    return nvidiaHasVertexStreamInterface(card) ?
        LP3(0x7e, struct NvidiaVertexStream*, CreateVertexStream, const struct RenderInfo*, surface, a0,
            const FLOAT*, attributes, a1, ULONG, rows, d0, , card) : (struct NvidiaVertexStream*)0;
}

static inline void nvidiaDeleteVertexStream(struct Library* card, const struct NvidiaVertexStream* stream)
{
    if (stream && nvidiaHasVertexStreamInterface(card)) {
        LP1NR(0x84, DeleteVertexStream, const struct NvidiaVertexStream*, stream, a0, , card);
    }
}

/* Same batching, ordering and return values as nvidiaDrawProgramBatch(). */
static inline LONG nvidiaDrawStreamBatch(struct Library* card, const struct NvidiaStreamBatchDraw* draws, ULONG count)
{
    return nvidiaHasVertexStreamInterface(card) ?
        LP2(0x8a, LONG, DrawStreamBatch, const struct NvidiaStreamBatchDraw*, draws, a0,
            ULONG, count, d0, , card) : NVIDIA_BATCH_REJECTED;
}

/* The board and library must remain open while a fence is in use. Fences
 * cover every earlier submitted draw on the board, including other clients. */
struct NvidiaBatchFence {
    struct BoardInfo* board;
    ULONG high, low;
};

enum {
    NVIDIA_QUEUE_FAILED = -1,
    NVIDIA_QUEUE_REJECTED = 0,
    NVIDIA_QUEUE_ACCEPTED = 1,
    NVIDIA_QUEUE_BUSY = 2,
    NVIDIA_FENCE_FAILED = -1,
    NVIDIA_FENCE_PENDING = 0,
    NVIDIA_FENCE_COMPLETE = 1
};

static inline BOOL nvidiaHasAsyncInterface(const struct Library* card)
{
    return card && (card->lib_Version > 1 || (card->lib_Version == 1 && card->lib_Revision >= 9)) &&
        card->lib_NegSize >= 156;
}

/* Source CPU arrays, uniforms, indices, and draw descriptions are copied
 * before acceptance. The linear P96 surface is used only to validate and
 * identify the board. Keep tiled color/depth storage and sampled resources
 * alive and unmodified until the fence retires. REJECTED and BUSY submit
 * nothing. BUSY returns the oldest outstanding fence. Never replay FAILED. */
static inline LONG nvidiaQueueStreamBatch(struct Library* card, const struct NvidiaStreamBatchDraw* draws,
    ULONG count, struct NvidiaBatchFence* fence)
{
    return nvidiaHasAsyncInterface(card) ?
        LP3(0x90, LONG, QueueStreamBatch, const struct NvidiaStreamBatchDraw*, draws, a0,
            ULONG, count, d0, struct NvidiaBatchFence*, fence, a1, , card) : NVIDIA_QUEUE_REJECTED;
}

static inline LONG nvidiaPollBatchFence(struct Library* card, const struct NvidiaBatchFence* fence)
{
    return nvidiaHasAsyncInterface(card) ?
        LP1(0x96, LONG, PollBatchFence, const struct NvidiaBatchFence*, fence, a0, , card) : NVIDIA_FENCE_FAILED;
}

static inline LONG nvidiaWaitBatchFence(struct Library* card, const struct NvidiaBatchFence* fence)
{
    return nvidiaHasAsyncInterface(card) ?
        LP1(0x9c, LONG, WaitBatchFence, const struct NvidiaBatchFence*, fence, a0, , card) : NVIDIA_FENCE_FAILED;
}

static inline BOOL nvidiaHasQueuedClearInterface(const struct Library* card)
{
    return card && (card->lib_Version > 1 || (card->lib_Version == 1 && card->lib_Revision >= 10)) &&
        card->lib_NegSize >= 162;
}

/* Enqueue NVIDIA_RENDER_CLEAR on the board's draw queue. The color and
 * depth/stencil targets remain owned by the caller through completion.
 * Return values and fence ordering are the same as nvidiaQueueStreamBatch. */
static inline LONG nvidiaQueueClear(struct Library* card, const struct G84RenderCommand* clear,
    const struct NvidiaStencilState* stencil, struct NvidiaBatchFence* fence)
{
    return nvidiaHasQueuedClearInterface(card) ?
        LP3(0xa2, LONG, QueueClear, const struct G84RenderCommand*, clear, a0,
            const struct NvidiaStencilState*, stencil, a1, struct NvidiaBatchFence*, fence, a2, , card) :
        NVIDIA_QUEUE_REJECTED;
}

/* One optional record per draw. front_face is the GL winding before the
 * viewport transform. cull_face is zero, FRONT, BACK or FRONT_AND_BACK.
 * The caller initializes size to sizeof(struct NvidiaRasterState). */
struct NvidiaRasterState {
    ULONG size;
    UWORD front_face, cull_face;
};

static inline BOOL nvidiaHasRasterInterface(const struct Library* card)
{
    return card && (card->lib_Version > 1 || (card->lib_Version == 1 && card->lib_Revision >= 11)) &&
        card->lib_NegSize >= 168;
}

/* Non-NULL fence selects the same queue and statuses as nvidiaQueueStreamBatch.
 * NULL fence completes synchronously and returns a NVIDIA_BATCH_* result.
 * An oversized single draw can use the synchronous path with its indices and
 * vertex streams intact. A NULL raster or member retains legacy raster state. */
static inline LONG nvidiaQueueRasterBatch(struct Library* card, const struct NvidiaStreamBatchDraw* draws,
    ULONG count, const struct NvidiaRasterState* const* raster, struct NvidiaBatchFence* fence)
{
    return nvidiaHasRasterInterface(card) ?
        LP4(0xa8, LONG, QueueRasterBatch, const struct NvidiaStreamBatchDraw*, draws, a0, ULONG, count, d0,
            const struct NvidiaRasterState* const*, raster, a2, struct NvidiaBatchFence*, fence, a1, , card) :
        NVIDIA_QUEUE_REJECTED;
}

static inline BOOL nvidiaHasQueuedStoreInterface(const struct Library *card)
{
    return card && (card->lib_Version > 1 || (card->lib_Version == 1 && card->lib_Revision >= 12)) &&
        card->lib_NegSize >= 174;
}

/* Enqueue a store into an owned P96 display bitmap. The source and board
 * must remain valid until the reported fence. P96 consumes its own pending
 * blits through WaitBlitter; other clients wait before touching either image. */
static inline LONG nvidiaQueueStore(struct Library *card, const struct G84RenderCommand *command,
    struct NvidiaBatchFence *fence)
{
    return nvidiaHasQueuedStoreInterface(card) ?
        LP2(0xae, LONG, QueueStore, const struct G84RenderCommand *, command, a0,
            struct NvidiaBatchFence *, fence, a1, , card) : NVIDIA_QUEUE_REJECTED;
}

#endif
