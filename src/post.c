/*
 * SPDX-License-Identifier: MIT
 * Copyright 2012 Red Hat Inc. (see COPYING.MIT)
 * Boot opcode semantics based on Nouveau nvkm/subdev/bios/init.c,
 * NetBSD nouveau_nvkm_subdev_bios_init.c revision 1.3 (Ben Skeggs).
 * G84 GPIO drive and mode fields: Nouveau gpio/nv50.c at fe6ff8d5d675c017, same license.
 */
#include "post.h"
#include <stddef.h>

struct Post {
    const uint8_t* image;
    unsigned size;
    struct G84Init init;
    const struct G84PostIo* io;
    unsigned offset;
    unsigned budget;
    bool enabled;
};

static unsigned word(const uint8_t* p)
{
    return p[0] | (unsigned)p[1] << 8;
}

static uint32_t dword(const uint8_t* p)
{
    return word(p) | (uint32_t)word(p + 2) << 16;
}

static unsigned length(const uint8_t* p, unsigned available, unsigned groups)
{
    switch (*p) {
        case 0x32: // IO_RESTRICT_PROG
        case 0x4a: // IO_RESTRICT_PLL2
            return available < 11 ? 0 : 11 + p[6] * 4;
        case 0x51: // CR_INDEX_ADDR
            return available < 5 ? 0 : 5 + p[4];
        case 0x58: // ZM_REG_SEQUENCE
            return available < 6 ? 0 : 6 + p[5] * 4;
        case 0x8f: // RAM_RESTRICT_ZM_REG_GROUP
            return available < 7 ? 0 : 7 + p[6] * groups * 4;
        case 0x33:
        case 0x6b:
        case 0x6f:
        case 0x75:
            return 2;
        case 0x53:
        case 0x56:
        case 0x5b:
        case 0x74:
            return 3;
        case 0x52:
            return 4;
        case 0x69:
            return 5;
        case 0x7a:
        case 0x90:
            return 9;
        case 0x37:
            return 11;
        case 0x6e:
            return 13;
        case 0x5f:
            return 22;
        case 0x36:
        case 0x38:
        case 0x63:
        case 0x71:
        case 0x72:
        case 0x8e:
            return 1;
        default:
            return 0;
    }
}

static const uint8_t* record(const struct Post* post, unsigned table, unsigned index, unsigned stride)
{
    unsigned offset = table + index * stride;
    if (!table || offset > post->size || stride > post->size - offset) {
        return NULL;
    }
    return post->image + offset;
}

static uint32_t shift(uint32_t value, unsigned bits)
{
    return bits < 32 ? value >> bits : bits > 224 ? value << (256 - bits) : 0;
}

static void updateBits(const struct G84PostIo* io, uint32_t reg, uint32_t mask, uint32_t value)
{
    io->write(io->context, reg, (io->read(io->context, reg) & ~mask) | value);
}

static bool resetGpio(const struct Post* post)
{
    if (post->size < 0x38) {
        return false;
    }
    unsigned dcb = word(post->image + 0x36);
    const uint8_t* header = record(post, dcb, 0, 12);
    if (!header || header[0] != 0x40 || header[1] < 12 || header[1] > post->size - dcb ||
        dword(header + 6) != 0x4edcbdcb) {
        return false;
    }
    unsigned table = word(header + 10);
    if (!table) {
        return true;
    }
    const uint8_t* gpio = record(post, table, 0, 4);
    if (!gpio || gpio[0] != 0x40 || gpio[1] < 4 || gpio[3] < 4 ||
        (unsigned)gpio[1] + gpio[2] * gpio[3] > post->size - table) {
        return false;
    }
    if (!post->io || !post->enabled) {
        return true;
    }

    static const uint32_t drive[] = {0xe104, 0xe108, 0xe280, 0xe284};
    for (unsigned i = 0; i < gpio[2]; ++i) {
        const uint8_t* entry = gpio + gpio[1] + i * gpio[3];
        if (entry[1] == 0xff) {
            continue;
        }
        unsigned line = entry[0] & 31;
        unsigned flags = entry[3];
        unsigned logic = (flags >> ((flags & 1) ? 5 : 3)) & 3;
        unsigned shift = (line & 7) * 4;
        updateBits(post->io, drive[line >> 3], 3u << shift, (logic ^ 2u) << shift);

        unsigned bit = line & 15;
        uint32_t mode = ((flags >> 1) & 1u) | ((flags & 4u) << 14);
        updateBits(post->io, line < 16 ? 0xe100 : 0xe28c, 0x10001u << bit, mode << bit);
    }
    return true;
}

static bool operation(struct Post* post, const uint8_t* p)
{
    const struct G84PostIo* io = post->io;
    void* ctx = io ? io->context : NULL;
    bool active = io && post->enabled;

    switch (*p) {
        case 0x38: // NOT
            post->enabled = !post->enabled;
            break;
        case 0x72: // RESUME
            post->enabled = true;
            break;
        case 0x75:   // CONDITION
        case 0x56: { // CONDITION_TIME
            const uint8_t* cond = record(post, post->init.conditions, p[1], 12);
            if (!cond) {
                return false;
            }
            if (active) {
                unsigned tries = 1;
                if (*p == 0x56) {
                    tries = p[2] > 1 ? 100 : p[2] * 50;
                }
                post->enabled = false;
                while (tries--) {
                    if ((io->read(ctx, dword(cond)) & dword(cond + 4)) == dword(cond + 8)) {
                        post->enabled = true;
                        break;
                    }
                    if (*p == 0x56) {
                        io->delay(ctx, 20000);
                    }
                }
            }
            break;
        }
        case 0x6f: { // MACRO
            const uint8_t* macro = record(post, post->init.macros, p[1], 8);
            if (!macro) {
                return false;
            }
            if (active) {
                io->write(ctx, dword(macro), dword(macro + 4));
            }
            break;
        }
        case 0x4a: { // IO_RESTRICT_PLL2
            uint32_t reg = dword(p + 7);
            unsigned first = 0, end = p[6];
            if (io) {
                if (!active) {
                    return true;
                }
                first = (io->read_index(ctx, word(p + 1), p[3]) & p[4]) >> (p[5] < 8 ? p[5] : 8);
                if (first >= end) {
                    return true;
                }
                end = first + 1;
            }
            for (unsigned i = first; i < end; ++i) {
                uint32_t khz = dword(p + 11 + 4 * i);
                if (i > first && khz == dword(p + 7 + 4 * i)) {
                    continue;
                }
                struct G84PllProgram clock;
                if (!calculateG84BootPll(post->image, post->size, post->init.pll_table, reg, khz, &clock)) {
                    return false;
                }
                if (active) {
                    updateBits(io, reg, clock.mask, clock.control);
                    io->write(ctx, reg + 4, clock.coefficient);
                }
            }
            break;
        }
        case 0x32: // IO_RESTRICT_PROG
            if (active) {
                unsigned index = (io->read_index(ctx, word(p + 1), p[3]) & p[4]) >> (p[5] < 8 ? p[5] : 8);
                if (index < p[6]) {
                    uint32_t data = dword(p + 11 + 4 * index);
                    io->write(ctx, dword(p + 7), data);
                }
            }
            break;
        case 0x8f:   // RAM_RESTRICT_ZM_REG_GROUP
        case 0x58: { // ZM_REG_SEQUENCE
            unsigned groups = *p == 0x58 ? 1 : post->init.groups;
            unsigned group = *p == 0x58 ? 0 : post->init.group;
            unsigned stride = *p == 0x58 ? 4 : p[5];
            unsigned count = *p == 0x58 ? p[5] : p[6];
            uint32_t reg = dword(p + 1);
            if (count && UINT32_MAX - reg < stride * (count - 1)) {
                return false;
            }
            const uint8_t* values = p + (*p == 0x58 ? 6 : 7);
            for (unsigned i = 0; active && i < count; ++i) {
                io->write(ctx, reg + stride * i, dword(values + 4 * (groups * i + group)));
            }
            break;
        }
        case 0x7a: // ZM_REG: preserve the PMC enable bit used by Nouveau.
            if (active) {
                uint32_t reg = dword(p + 1);
                io->write(ctx, reg, dword(p + 5) | (reg == 0x200));
            }
            break;
        case 0x6e: // NV_REG
            if (active) {
                uint32_t reg = dword(p + 1);
                io->write(ctx, reg, (io->read(ctx, reg) & dword(p + 5)) | dword(p + 9));
            }
            break;
        case 0x90: // COPY_ZM_REG
            if (active) {
                io->write(ctx, dword(p + 5), io->read(ctx, dword(p + 1)));
            }
            break;
        case 0x5f: // COPY_NV_REG
            if (active) {
                uint32_t data = shift(io->read(ctx, dword(p + 1)), p[5]) & dword(p + 6);
                uint32_t reg = dword(p + 14);
                io->write(ctx, reg, (io->read(ctx, reg) & dword(p + 18)) | (data ^ dword(p + 10)));
            }
            break;
        case 0x37: // COPY to an indexed VGA register
            if (active) {
                uint8_t value = shift(io->read(ctx, dword(p + 1)), p[5]) & p[6];
                unsigned port = word(p + 7);
                io->write_index(ctx, port, p[9], (io->read_index(ctx, port, p[9]) & p[10]) | value);
            }
            break;
        case 0x51: // CR_INDEX_ADDR: restore the latch after programming the sequence.
            if (active) {
                uint8_t saved = io->read_index(ctx, 0x3d4, p[1]);
                for (unsigned i = 0; i < p[4]; ++i) {
                    io->write_index(ctx, 0x3d4, p[1], p[3] + i);
                    io->write_index(ctx, 0x3d4, p[2], p[5 + i]);
                }
                io->write_index(ctx, 0x3d4, p[1], saved);
            }
            break;
        case 0x52: // CR
            if (active) {
                io->write_index(ctx, 0x3d4, p[1], (io->read_index(ctx, 0x3d4, p[1]) & p[2]) | p[3]);
            }
            break;
        case 0x53: // ZM_CR
            if (active) {
                io->write_index(ctx, 0x3d4, p[1], p[2]);
            }
            break;
        case 0x69: // IO, including the NV50 display enable sequence
            return !active || io->port_mask(ctx, word(p + 1), p[3], p[4]);
        case 0x74: // TIME
            if (active) {
                io->delay(ctx, word(p + 1));
            }
            break;
        case 0x8e: // GPIO
            return resetGpio(post);
        case 0x63: // COMPUTE_MEM has no meminit callback on NV50/G84.
            break;
        default:
            return false;
    }
    return true;
}

static bool walk(struct Post* post, unsigned* pc, unsigned depth, bool repeat)
{
    while (*pc < post->size) {
        unsigned here = *pc;
        post->offset = here;
        if (depth > 16 || !post->budget) {
            return false;
        }
        --post->budget;
        const uint8_t* p = post->image + here;
        unsigned bytes = length(p, post->size - here, post->init.groups);
        if (!bytes || bytes > post->size - here) {
            return false;
        }
        *pc += bytes;

        if (*p == 0x71 || *p == 0x36) {
            return repeat == (*p == 0x36);
        }
        if (*p == 0x33) {
            unsigned body = *pc;
            // Nouveau falls through the body once when the repeat count is zero.
            unsigned count = p[1] ? p[1] : 1;
            for (unsigned i = 0; i < count; ++i) {
                *pc = body;
                if (!walk(post, pc, depth + 1, true)) {
                    return false;
                }
            }
        } else if (*p == 0x5b || *p == 0x6b) {
            unsigned target;
            if (*p == 0x6b) {
                const uint8_t* entry = record(post, post->init.script_table, p[1], 2);
                if (!entry) {
                    return false;
                }
                target = word(entry);
            } else {
                target = word(p + 1);
            }
            if (target && (!post->io || post->enabled) && !walk(post, &target, depth + 1, false)) {
                return false;
            }
        } else if (!operation(post, p)) {
            return false;
        }
    }
    post->offset = *pc;
    return false;
}

static bool bootScripts(struct Post* post)
{
    post->budget = 65536;
    for (unsigned i = 0; i <= post->init.scripts; ++i) {
        unsigned pc =
            i == post->init.scripts ? post->init.last_script : word(post->image + post->init.script_table + i * 2);
        post->enabled = true;
        if (pc && !walk(post, &pc, 0, false)) {
            return false;
        }
    }
    return true;
}

bool runG84Post(const uint8_t* image, unsigned size, unsigned strap, const struct G84PostIo* io, unsigned* failure)
{
    struct Post post = {.image = image, .size = size};
    bool ok = describeG84Init(image, size, strap, &post.init) && bootScripts(&post);
    if (ok && io) {
        post.io = io;
        ok = io->read && io->write && io->read_index && io->write_index && io->port_mask && io->delay &&
            bootScripts(&post);
    }
    if (!ok && failure) {
        *failure = post.offset;
    }
    return ok;
}
