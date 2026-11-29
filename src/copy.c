/* SPDX-License-Identifier: MPL-2.0 */
#include <stddef.h>
#include <exec/execbase.h>
#define __NOLIBBASE__
#include <proto/exec.h>

/* Aggregate copies emitted by the freestanding compiler. */
void* memcpy(void* destination, const void* source, size_t size)
{
    struct ExecBase* SysBase = *(struct ExecBase**)4UL;

    CopyMem((APTR)source, destination, size);
    return destination;
}
