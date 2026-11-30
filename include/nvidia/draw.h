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

#endif
