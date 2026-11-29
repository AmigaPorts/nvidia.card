/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "g84.h"

/* Operations on the owned GPU. VGA ports refer to its local VGA aperture. */
struct G84PostIo {
    void* context;
    uint32_t (*read)(void* context, uint32_t reg);
    void (*write)(void* context, uint32_t reg, uint32_t value);
    uint8_t (*read_index)(void* context, unsigned port, unsigned index);
    void (*write_index)(void* context, unsigned port, unsigned index, uint8_t value);
    bool (*port_mask)(void* context, unsigned port, uint8_t preserve, uint8_t value);
    bool (*pll)(void* context, uint32_t reg, uint32_t khz);
    bool (*gpio_reset)(void* context);
    void (*delay)(void* context, unsigned microseconds);
};

/* With no I/O backend, validate all boot paths without accessing the GPU. */
bool runG84Post(const uint8_t* image, unsigned size, unsigned strap, const struct G84PostIo* io, unsigned* failure);
