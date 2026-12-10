/* SPDX-License-Identifier: MPL-2.0 */
#include <rtg3d/driver.h>

void configureRtgViewport(const struct RTG3DRasterState* state, ULONG height, BOOL image, FLOAT* scale, FLOAT* translate)
{
    const struct RTG3DRect* viewport = &state->viewport;
    scale[0] = 0.5f * viewport->width;
    scale[1] = (image ? 0.5f : -0.5f) * viewport->height;
    scale[2] = (state->depthFar - state->depthNear) * 0.5f;
    translate[0] = viewport->x + scale[0];
    translate[1] = (image ? (FLOAT)viewport->y : height - (FLOAT)viewport->y) + scale[1];
    translate[2] = state->depthNear + scale[2];
}
