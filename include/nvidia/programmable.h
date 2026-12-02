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

#endif
