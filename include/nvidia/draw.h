/* SPDX-License-Identifier: MPL-2.0 */
#ifndef NVIDIA_DRAW_H
#define NVIDIA_DRAW_H

#include <exec/libraries.h>
#include <inline/macros.h>

struct BoardInfo;
struct RenderInfo;

/* Color components are UNORM8, red in bits 0..7 and alpha in 24..31. */
struct G84ClipVertex {
    FLOAT x, y, z, w;
    ULONG rgba;
};

/* Clip-space vertices pass through the viewport (NDC * scale + translate).
 * Scissor coordinates are relative to the top-left of the P96 surface. */
struct G84DrawTarget {
    struct RenderInfo* surface;
    UWORD width, height;
    UWORD scissor_x, scissor_y, scissor_width, scissor_height;
    FLOAT scale[3];
    FLOAT translate[3];
};

enum { NVIDIA_TRIANGLE_BATCH_MAX = 768 };

static inline BOOL nvidiaHasDrawingInterface(const struct Library* card)
{
    return card && (card->lib_Version > 1 || (card->lib_Version == 1 && card->lib_Revision >= 1)) &&
        card->lib_NegSize >= 48;
}

/* Draw independent, smoothly shaded triangles into card-owned RGB565PC or BGRA8
 * VRAM. Color writes complete before success is returned. */
static inline BOOL nvidiaDrawTriangles(struct Library* card, const struct G84DrawTarget* target,
    const struct G84ClipVertex* vertices, UWORD count)
{
    return nvidiaHasDrawingInterface(card) && LP3(0x2a, BOOL, DrawTriangles, const struct G84DrawTarget*, target, a0,
        const struct G84ClipVertex*, vertices, a1, UWORD, count, d0, , card);
}

/* Identify the owner of a locked P96 bitmap before allocating offscreen memory
 * through its BoardInfo. Keep the card open while using the returned board. */
static inline struct BoardInfo* nvidiaDrawingBoard(struct Library* card, const struct RenderInfo* surface)
{
    if (!nvidiaHasDrawingInterface(card)) {
        return (struct BoardInfo*)0;
    }

    return LP1(0x30, struct BoardInfo*, DrawingBoard, const struct RenderInfo*, surface, a0, , card);
}

/* Revision 1.2 adds tiled 3D surfaces. The caller owns the card memory and
 * retains it until the synchronous command completes. Tile mode 0 uses one
 * 64-byte by 4-row GOB on Tesla or one 64-byte by 8-row GOB on Maxwell.
 * Round pitch to 64 bytes, height to a whole GOB, and each plane start and size to
 * 4 KiB. G84 depth storage uses 32-bit floating-point samples. */
struct G84TextureView {
    APTR rgba; /* RGBA8 bytes in card-owned, 256-byte-aligned VRAM */
    ULONG pitch;
    UWORD width, height;
    UBYTE clamp_s, clamp_t, min_linear, mag_linear;
};

struct G84TextureCoordinates {
    FLOAT s0, t0, s1, t1;
};

struct G84RenderState {
    struct G84DrawTarget target;
    APTR color;
    APTR depth;
    UBYTE depth_bits;
    UBYTE color_mask; /* RGBA in bits 0..3 */
    UWORD depth_func; /* GL comparison or zero for disabled depth testing */
    UWORD alpha_func;
    UBYTE depth_write;
    UBYTE blend;
    FLOAT alpha_ref;
    UBYTE polygon_offset;
    FLOAT offset_factor, offset_units;
    UWORD src_rgb, dst_rgb, src_alpha, dst_alpha;
    UWORD equation_rgb, equation_alpha;
    FLOAT blend_color[4];
    struct G84TextureView textures[2];
};

enum G84RenderOperation {
    NVIDIA_RENDER_DRAW, NVIDIA_RENDER_CLEAR, NVIDIA_RENDER_LOAD, NVIDIA_RENDER_STORE
};

struct G84RenderCommand {
    const struct G84RenderState* state;
    const struct G84ClipVertex* vertices;
    const struct G84TextureCoordinates* coordinates;
    UWORD count, operation;
    UBYTE clear_depth, clear_channels;
    FLOAT depth_value;
    FLOAT color_value[4];
};

static inline BOOL nvidiaHasRenderInterface(const struct Library* card)
{
    return nvidiaHasDrawingInterface(card) && card->lib_NegSize >= 54 &&
        (card->lib_Version > 1 || card->lib_Revision >= 2);
}

static inline BOOL nvidiaRender(struct Library* card, const struct G84RenderCommand* command)
{
    return nvidiaHasRenderInterface(card) && LP1(0x36, BOOL, Render, const struct G84RenderCommand*, command, a0, , card);
}

#endif
