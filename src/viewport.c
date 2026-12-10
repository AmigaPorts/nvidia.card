/* SPDX-License-Identifier: MPL-2.0 */
#include <rtg3d/driver.h>

void configureRtgViewport(const struct RTG3DRasterState* state, ULONG height, FLOAT* scale, FLOAT* translate)
{
    const struct RTG3DRect* viewport = &state->viewport;
    scale[0] = 0.5f * viewport->width;
    scale[1] = -0.5f * viewport->height;
    scale[2] = (state->depthFar - state->depthNear) * 0.5f;
    translate[0] = viewport->x + scale[0];
    translate[1] = height - (FLOAT)viewport->y + scale[1];
    translate[2] = state->depthNear + scale[2];
}
