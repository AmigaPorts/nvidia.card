/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

struct Gm206RomPart {
    unsigned size;
    unsigned type;
    bool last;
};

enum Gm206RomStatus { GM206_ROM_INVALID, GM206_ROM_INCOMPLETE, GM206_ROM_OK };

// A complete header describes the extent. The caller verifies the image data is present.
enum Gm206RomStatus inspectGm206RomPart(const uint8_t* part, unsigned available, struct Gm206RomPart* out);

const uint8_t* gm206RomTable(const uint8_t* image, unsigned size, unsigned offset, unsigned version,
    unsigned header, unsigned stride);
const uint8_t* gm206Dcb(const uint8_t* image, unsigned size);
const uint8_t* gm206GpioTable(const uint8_t* image, unsigned size);
