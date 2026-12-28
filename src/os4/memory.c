/* SPDX-License-Identifier: MPL-2.0 */
/* Adapted from AmigaPorts/pcie.library d5dbcaef87cc952bf102543d3f1e883821d484dd
 * src/os4/memory.c (MPL-2.0). See LICENSE. */
#include <stddef.h>

// GCC can emit calls for aggregate initialization and structure assignment.
// A Kickstart module has no C runtime during cold start.
void* memset(void* destination, int value, size_t size)
{
    unsigned char* bytes = destination;

    for (size_t i = 0; i < size; ++i) {
        bytes[i] = (unsigned char)value;
    }

    return destination;
}

void* memcpy(void* destination, const void* source, size_t size)
{
    unsigned char* output = destination;
    const unsigned char* input = source;

    for (size_t i = 0; i < size; ++i) {
        output[i] = input[i];
    }

    return destination;
}
