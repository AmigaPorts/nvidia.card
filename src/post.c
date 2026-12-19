/*
 * SPDX-License-Identifier: MIT
 * Copyright 2012 Red Hat Inc. (see COPYING.MIT)
 * Boot opcode semantics based on Nouveau nvkm/subdev/bios/init.c,
 * NetBSD nouveau_nvkm_subdev_bios_init.c revision 1.3 (Ben Skeggs).
 * Digital output tables and scripts: Nouveau bios/disp.c and disp/nv50.c at
 * fe6ff8d5d675c017 (Ben Skeggs, MIT, Copyright 2012 Red Hat Inc.).
 * Maxwell display supervisor phases and dividers: Nouveau disp/{gf119,nv50}.c (same license).
 * VGA aperture: Nouveau disp/vga.c at fe6ff8d5d675c017, same license.
 * G84 GPIO drive and mode fields: Nouveau gpio/nv50.c at fe6ff8d5d675c017, same license.
 */
#include "post.h"
#include "gm206.h"
#include "vga.h"
#include <stddef.h>

struct Post {
    const uint8_t* image;
    unsigned size;
    struct G84Init init;
    const struct NvidiaPostIo* io;
    unsigned offset;
    unsigned budget;
    bool enabled;
    bool tmds;
    unsigned sor;
    const struct Gm206ScriptTarget* gm206;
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
        case 0x98: // AUXCH
            return available < 6 ? 0 : 6 + 2 * p[5];
        case 0x3a: // GENERIC_CONDITION
            return 3;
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
        case 0x47:
        case 0x48:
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

static void updateBits(const struct NvidiaPostIo* io, uint32_t reg, uint32_t mask, uint32_t value)
{
    io->write(io->context, reg, (io->read(io->context, reg) & ~mask) | value);
}

#define G84_PRMIO 0x601000u

static uint8_t readIndex(const struct NvidiaPostIo* io, unsigned port, unsigned index)
{
    io->write_byte(io->context, G84_PRMIO + port, index);
    return io->read_byte(io->context, G84_PRMIO + port + 1);
}

static void writeIndex(const struct NvidiaPostIo* io, unsigned port, unsigned index, uint8_t value)
{
    io->write_byte(io->context, G84_PRMIO + port, index);
    io->write_byte(io->context, G84_PRMIO + port + 1, value);
}

bool readG84BootCrtc(const struct NvidiaPostIo* io, uint8_t* cr00, uint8_t* cr1a)
{
    return io && readNvidiaBootCrtc(io->context, io->read_byte, io->write_byte, cr00, cr1a);
}

static void enableVga(const struct NvidiaPostIo* io)
{
    // NV50 display reset sequence used by INIT_IO before setting VGA Enable.
    updateBits(io, 0x614100, 0xf0800000, 0x00800000);
    updateBits(io, 0x00e18c, 0x00020000, 0x00020000);
    updateBits(io, 0x614900, 0xf0800000, 0x00800000);
    updateBits(io, 0x000200, 0x40000000, 0);
    io->delay(io->timer, 10000);
    updateBits(io, 0x00e18c, 0x00020000, 0);
    updateBits(io, 0x000200, 0x40000000, 0x40000000);
    io->write(io->context, 0x614100, 0x00800018);
    io->write(io->context, 0x614900, 0x00800018);
    io->delay(io->timer, 10000);
    io->write(io->context, 0x614100, 0x10000018);
    io->write(io->context, 0x614900, 0x10000018);
}

static bool indexedPort(unsigned port)
{
    return port == 0x3c4 || port == 0x3ce || port == 0x3d4;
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

// G84 main scripts use direct, aligned BAR0 offsets. Encoder-relative
// addresses need an output context and cannot be used in these scripts.
static bool validReg(uint32_t reg)
{
    return !(reg & 0xff000003u);
}

// Firmware display scripts can address the selected output and head relative
// to their register banks. Boot scripts use direct BAR0 offsets.
static bool scriptRegister(const struct Post* post, uint32_t* reg, unsigned span)
{
    if (post->gm206) {
        uint32_t flags = *reg & 0xe0000000;
        uint32_t offset = *reg & ~flags;
        if ((flags & 0x20000000) && !(flags & 0x40000000)) {
            return false;
        }
        if (flags & 0x80000000) {
            offset += post->gm206->head * 0x800;
        }
        if (flags & 0x40000000) {
            offset += post->gm206->sor * 0x800;
            if ((flags & 0x20000000) && post->gm206->link == 2) {
                offset += 0x80;
            }
        }
        // External DP link scripts also select the VBIOS spread-spectrum PLL.
        if (post->gm206->dp_io && !span &&
            (offset == 0xe800 || offset == 0xe820 || offset == 0xea80 || offset == 0xe804 ||
                (!post->enabled && offset >= 0xd600 && offset < 0xd700))) {
            *reg = offset;
            return true;
        }
        // TMDS scripts address display MMIO. VGA indexed I/O is handled by CR.
        if ((offset & 3) || offset < 0x610000 || offset > 0x61fffc || span > 0x61fffc - offset) {
            return false;
        }
        *reg = offset;
        return true;
    }

    if (post->tmds) {
        if (*reg < 0x4061c000 || *reg > 0x4061c7fc || (*reg & 3) || span > 0x4061c7fc - *reg) {
            return false;
        }
        *reg = (*reg & 0xffffff) + post->sor * 0x800;
        return true;
    }
    return validReg(*reg) && span <= 0xfffffc - *reg;
}

static bool operation(struct Post* post, const uint8_t* p)
{
    const struct NvidiaPostIo* io = post->io;
    void* ctx = io ? io->context : NULL;
    bool active = io && post->enabled;

    switch (*p) {
        case 0x3a:
            // Only external DisplayPort routes reach this interpreter.
            if (!post->gm206 || !post->gm206->dp_io || (p[1] != 0 && p[1] != 5)) {
                return false;
            }
            if (active && p[1] == 5) {
                uint8_t caps;
                if (!gm206Aux(post->gm206->dp_io, post->gm206->aux, 9, 0x0d, &caps, 1)) {
                    return false;
                }
                post->enabled = (caps & 1) != 0;
            } else {
                post->enabled = false;
            }
            break;
        case 0x98: {
            unsigned address = dword(p + 1);
            if (!post->gm206 || !post->gm206->dp_io || (address != 0x107 && address != 0x102 && address != 0x10a)) {
                return false;
            }
            for (unsigned i = 0; active && i < p[5]; ++i) {
                uint8_t value;
                if (!gm206Aux(post->gm206->dp_io, post->gm206->aux, 9, address, &value, 1)) {
                    return false;
                }
                value = (value & p[6 + i * 2]) | p[7 + i * 2];
                if (!gm206Aux(post->gm206->dp_io, post->gm206->aux, 8, address, &value, 1)) {
                    return false;
                }
            }
            break;
        }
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
            uint32_t reg = dword(cond);
            if (!scriptRegister(post, &reg, 0)) {
                return false;
            }
            if (active) {
                unsigned tries = 1;
                if (*p == 0x56) {
                    tries = p[2] > 1 ? 100 : p[2] * 50;
                }
                post->enabled = false;
                while (tries--) {
                    if ((io->read(ctx, reg) & dword(cond + 4)) == dword(cond + 8)) {
                        post->enabled = true;
                        break;
                    }
                    if (*p == 0x56) {
                        io->delay(io->timer, 20000);
                    }
                }
            }
            break;
        }
        case 0x6f: { // MACRO
            const uint8_t* macro = record(post, post->init.macros, p[1], 8);
            if (!macro || !validReg(dword(macro))) {
                return false;
            }
            if (active) {
                io->write(ctx, dword(macro), dword(macro + 4));
            }
            break;
        }
        case 0x4a: { // IO_RESTRICT_PLL2
            if (!indexedPort(word(p + 1))) {
                return false;
            }
            uint32_t reg = dword(p + 7);
            unsigned first = 0, end = p[6];
            if (io) {
                if (!active) {
                    return true;
                }
                first = (readIndex(io, word(p + 1), p[3]) & p[4]) >> (p[5] < 8 ? p[5] : 8);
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
            if (!indexedPort(word(p + 1)) || !validReg(dword(p + 7))) {
                return false;
            }
            if (active) {
                unsigned index = (readIndex(io, word(p + 1), p[3]) & p[4]) >> (p[5] < 8 ? p[5] : 8);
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
            if ((count > 1 && (stride & 3)) || !scriptRegister(post, &reg, count ? stride * (count - 1) : 0)) {
                return false;
            }
            const uint8_t* values = p + (*p == 0x58 ? 6 : 7);
            for (unsigned i = 0; active && i < count; ++i) {
                io->write(ctx, reg + stride * i, dword(values + 4 * (groups * i + group)));
            }
            break;
        }
        case 0x47: // ANDN_REG
        case 0x48: { // OR_REG
            uint32_t reg = dword(p + 1);
            if (!post->gm206 || !scriptRegister(post, &reg, 0)) {
                return false;
            }
            if (active) {
                uint32_t bits = dword(p + 5);
                updateBits(io, reg, bits, *p == 0x48 ? bits : 0);
            }
            break;
        }
        case 0x7a: { // ZM_REG: preserve the PMC enable bit used by Nouveau.
            uint32_t reg = dword(p + 1);
            if (!scriptRegister(post, &reg, 0)) {
                return false;
            }
            if (active) {
                io->write(ctx, reg, dword(p + 5) | (reg == 0x200));
            }
            break;
        }
        case 0x6e: { // NV_REG
            uint32_t reg = dword(p + 1);
            if (!scriptRegister(post, &reg, 0)) {
                return false;
            }
            if (active) {
                io->write(ctx, reg, (io->read(ctx, reg) & dword(p + 5)) | dword(p + 9));
            }
            break;
        }
        case 0x90: // COPY_ZM_REG
            if (!validReg(dword(p + 1)) || !validReg(dword(p + 5))) {
                return false;
            }
            if (active) {
                io->write(ctx, dword(p + 5), io->read(ctx, dword(p + 1)));
            }
            break;
        case 0x5f: { // COPY_NV_REG
            uint32_t src = dword(p + 1);
            uint32_t reg = dword(p + 14);
            if (!scriptRegister(post, &src, 0) || !scriptRegister(post, &reg, 0)) {
                return false;
            }
            if (active) {
                uint32_t data = shift(io->read(ctx, src), p[5]) & dword(p + 6);
                io->write(ctx, reg, (io->read(ctx, reg) & dword(p + 18)) | (data ^ dword(p + 10)));
            }
            break;
        }
        case 0x37: // COPY to an indexed VGA register
            if (!indexedPort(word(p + 7)) || !validReg(dword(p + 1))) {
                return false;
            }
            if (active) {
                uint8_t value = shift(io->read(ctx, dword(p + 1)), p[5]) & p[6];
                unsigned port = word(p + 7);
                writeIndex(io, port, p[9], (readIndex(io, port, p[9]) & p[10]) | value);
            }
            break;
        case 0x51: // CR_INDEX_ADDR: restore the latch after programming the sequence.
            if (active) {
                uint8_t saved = readIndex(io, 0x3d4, p[1]);
                for (unsigned i = 0; i < p[4]; ++i) {
                    writeIndex(io, 0x3d4, p[1], p[3] + i);
                    writeIndex(io, 0x3d4, p[2], p[5 + i]);
                }
                writeIndex(io, 0x3d4, p[1], saved);
            }
            break;
        case 0x52: // CR
            if (active) {
                writeIndex(io, 0x3d4, p[1], (readIndex(io, 0x3d4, p[1]) & p[2]) | p[3]);
            }
            break;
        case 0x53: // ZM_CR
            if (active) {
                writeIndex(io, 0x3d4, p[1], p[2]);
            }
            break;
        case 0x69: { // IO
            unsigned port = word(p + 1);
            if (port < 0x3b0 || port > 0x3df) {
                return false;
            }
            if (active) {
                if (port == 0x3c3 && p[4] == 1) {
                    enableVga(io);
                }
                uint32_t reg = G84_PRMIO + port;
                io->write_byte(ctx, reg, (io->read_byte(ctx, reg) & p[3]) | p[4]);
            }
            break;
        }
        case 0x74: // TIME
            if (active) {
                io->delay(io->timer, word(p + 1));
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

        if (post->gm206) {
            switch (*p) {
                case 0x3a:
                case 0x98:
                case 0x47:
                case 0x48:
                case 0x52:
                case 0x56:
                case 0x58:
                case 0x5b:
                case 0x5f:
                case 0x6e:
                case 0x71:
                case 0x72:
                case 0x74:
                case 0x75:
                case 0x7a:
                    break;
                default:
                    return false;
            }
        }
        if (post->tmds && *p != 0x58 && *p != 0x5b && *p != 0x6e && *p != 0x71) {
            return false;
        }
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

bool runG84Post(const uint8_t* image, unsigned size, unsigned strap, const struct NvidiaPostIo* io, unsigned* failure)
{
    struct Post post = {.image = image, .size = size};
    bool ok = describeG84Init(image, size, strap, &post.init) && bootScripts(&post);
    if (ok && io) {
        post.io = io;
        ok = io->read && io->write && io->read_byte && io->write_byte && io->delay;
        if (ok) {
            // NV50 preinit unlocks extended CRTC registers after deciding to POST.
            writeIndex(io, 0x3d4, 0x3f, 0x57);
            ok = bootScripts(&post);
        }
    }
    if (!ok && failure) {
        *failure = post.offset;
    }
    return ok;
}

static bool runTmdsScript(struct Post* post, unsigned script, const struct NvidiaPostIo* io)
{
    if (!script) {
        return true;
    }

    post->budget = 65536;
    post->enabled = true;
    unsigned pc = script;
    if (!walk(post, &pc, 0, false)) {
        return false;
    }
    if (!io) {
        return true;
    }

    post->io = io;
    post->enabled = true;
    post->budget = 65536;
    pc = script;
    return walk(post, &pc, 0, false);
}

bool runG84TmdsScript(const uint8_t* image, unsigned size, unsigned script, unsigned sor, const struct NvidiaPostIo* io)
{
    if (!image || sor > 3 || (io && (!io->read || !io->write))) {
        return false;
    }

    struct Post post = {.image = image, .size = size, .tmds = true, .sor = sor};
    return runTmdsScript(&post, script, io);
}

bool runGm206TmdsScript(const uint8_t* image, unsigned size, unsigned script,
    const struct Gm206ScriptTarget* target, const struct NvidiaPostIo* io)
{
    if (!image || !target || target->head >= NVIDIA_MAX_HEADS || target->sor >= GM206_MAX_SORS ||
        target->link < 1 || target->link > 2 ||
        (target->conditions && (target->conditions > UINT16_MAX || target->conditions >= size)) ||
        (io && (!io->read || !io->write || !io->read_byte || !io->write_byte || !io->delay))) {
        return false;
    }

    struct Post post = {.image = image, .size = size, .init.conditions = target->conditions, .gm206 = target};
    return runTmdsScript(&post, script, io);
}

static bool findOutputScripts(const uint8_t* image, unsigned size, unsigned table, unsigned type, unsigned pads,
    unsigned pad_links, unsigned tx_link, unsigned head, uint32_t hz, struct NvidiaTmdsScripts* scripts)
{
    if (!image || !table || table > size || size - table < 5 || !scripts || head >= 4 ||
        !pads || pads > 15 || !pad_links || pad_links > 3 || (type == 2 && tx_link != 1 && tx_link != 2)) {
        return false;
    }
    const uint8_t* dir = image + table;
    if (dir[0] < 0x20 || dir[0] > 0x22 || dir[1] < 5 || dir[2] < 2 || dir[4] < 10 ||
        (unsigned)dir[1] + dir[2] * dir[3] > size - table) {
        return false;
    }

    unsigned link = pad_links == 2 ? 2 : 1;
    unsigned mask = pads | (link << 6) | (0x100u << head);
    for (unsigned i = 0; i < dir[3]; ++i) {
        unsigned offset = word(dir + dir[1] + dir[2] * i);
        if (!offset) {
            continue;
        }
        if (offset > size || dir[4] > size - offset) {
            return false;
        }
        const uint8_t* out = image + offset;
        unsigned wiring = word(out + 2) | (dir[0] == 0x20 ? 0xc0 : 0);
        if (word(out) != type || (wiring & mask) != mask) {
            continue;
        }
        if (dir[4] + 6u * out[5] > size - offset) {
            return false;
        }
        for (unsigned j = 0; j < out[5]; ++j) {
            const uint8_t* config = out + dir[4] + 6 * j;
            if ((config[0] != tx_link && config[0] != 0xff) || config[1] != 0) {
                continue;
            }
            struct NvidiaTmdsScripts result = {.init = word(out + 6),
                .off = {word(out + 8), dir[4] >= 12 ? word(out + 10) : 0}};
            for (unsigned stage = 0; stage < 2; ++stage) {
                unsigned cmp = word(config + 2 + stage * 2);
                while (cmp) {
                    if (cmp > size || size - cmp < 4) {
                        return false;
                    }
                    if (word(image + cmp) <= hz / 10000) {
                        result.on[stage] = word(image + cmp + 2);
                        break;
                    }
                    cmp += 4;
                }
            }
            if (result.init >= size || result.on[0] >= size || result.on[1] >= size ||
                result.off[0] >= size || result.off[1] >= size) {
                return false;
            }
            *scripts = result;
            return true;
        }
    }
    return false;
}

bool findNvidiaTmdsScripts(const uint8_t* image, unsigned size, unsigned table, unsigned pads,
    unsigned pad_links, unsigned tx_link, unsigned head, uint32_t hz, struct NvidiaTmdsScripts* scripts)
{
    return findOutputScripts(image, size, table, 2, pads, pad_links, tx_link, head, hz, scripts);
}

bool prepareGm206DpMode(const uint8_t* image, const struct Gm206DisplayDirectory* directory,
    const struct Gm206Hdmi* port, unsigned head, unsigned sor, unsigned hz, unsigned width, unsigned total,
    const struct Gm206HdmiIo* io, struct Gm206TmdsMode* mode)
{
    uint8_t caps[16];
    if (!port || !port->native_dp || !directory || !mode || head >= NVIDIA_MAX_HEADS ||
        !(port->heads & (1u << head)) || sor >= GM206_MAX_SORS || !gm206Aux(io, port->aux, 9, 0, caps, 16)) {
        return false;
    }

    // The crossbar routes either physical pad link to SOR link A.
    unsigned size = directory->legacy_size;
    struct Gm206TmdsMode result = {.target = {.head = head, .sor = sor, .link = 1,
        .conditions = directory->conditions, .dp_io = io, .aux = port->aux}};
    if (!calculateGm206PixelClock(image, size, directory->pll_table, head, hz, &result.clock) ||
        !planGm206Dp(image, size, directory->dp_table, port, caps, result.clock.hz, width, total, &result.dp) ||
        !findOutputScripts(image, size, directory->table, 6, port->pads, port->links, 8, head, hz, &result.scripts)) {
        return false;
    }

    const unsigned steps[] = {result.scripts.init, result.scripts.off[0], result.scripts.off[1],
        result.scripts.on[0], result.scripts.on[1], result.dp.before, result.dp.after, result.dp.configure,
        result.dp.spread, result.dp.disable};
    for (unsigned i = 0; i < sizeof(steps) / sizeof(*steps); ++i) {
        if (!runGm206TmdsScript(image, size, steps[i], &result.target, NULL)) {
            return false;
        }
    }

    *mode = result;
    return true;
}

bool prepareGm206TmdsMode(const uint8_t* image, const struct Gm206DisplayDirectory* directory,
    const struct Gm206Hdmi* port, unsigned head, unsigned sor, unsigned tx_link, uint32_t hz,
    struct Gm206TmdsMode* mode)
{
    // Higher TMDS rates require sink scrambling and a different clock ratio.
    if (!directory || !port || !mode || head >= NVIDIA_MAX_HEADS || !(port->heads & (1u << head)) ||
        sor >= GM206_MAX_SORS || (tx_link != 1 && tx_link != 2) || !hz || hz > 340000000) {
        return false;
    }

    struct Gm206TmdsMode result = {.target = {.head = head, .sor = sor, .link = tx_link,
        .conditions = directory->conditions}};
    unsigned size = directory->legacy_size;
    if (!findNvidiaTmdsScripts(image, size, directory->table, port->pads, port->links, tx_link, head, hz,
            &result.scripts) || !calculateGm206PixelClock(image, size, directory->pll_table, head, hz, &result.clock)) {
        return false;
    }

    const unsigned steps[] = {result.scripts.init, result.scripts.off[0], result.scripts.off[1],
        result.scripts.on[0], result.scripts.on[1]};
    for (unsigned i = 0; i < sizeof(steps) / sizeof(*steps); ++i) {
        if (!runGm206TmdsScript(image, size, steps[i], &result.target, NULL)) {
            return false;
        }
    }

    *mode = result;
    return true;
}

static bool setDisplayClockBits(const struct Gm206HdmiIo* io, unsigned reg, uint32_t mask, uint32_t bits)
{
    if (io->registers.size < reg + 4) {
        return false;
    }
    void* ctx = io->registers.context;
    uint32_t value = io->registers.read32(ctx, reg);
    if (value == UINT32_MAX) {
        return false;
    }
    io->write32(ctx, reg, (value & ~mask) | bits);
    return true;
}

bool runGm206TmdsPhase(const uint8_t* image, unsigned size, const struct NvidiaPostIo* firmware_io,
    const struct Gm206HdmiIo* display_io, unsigned head, unsigned phase, uint32_t head_events,
    const struct Gm206TmdsMode* armed, const struct Gm206TmdsMode* pending)
{
    if (((armed || pending) && (!image || !size || !firmware_io)) || !display_io || !display_io->registers.read32 || !display_io->write32 ||
        head >= NVIDIA_MAX_HEADS || (phase != 1 && phase != 2 && phase != 4) ||
        (armed && armed->target.head != head) || (pending && pending->target.head != head)) {
        return false;
    }

    bool output_change = (head_events & 0x1000) != 0;
    if (armed && output_change && phase != 4 &&
        !runGm206TmdsScript(image, size, armed->scripts.off[phase - 1], &armed->target, firmware_io)) {
        return false;
    }
    if (!pending) {
        return true;
    }

    if (phase == 2 && (head_events & 0x10000) &&
        !programGm206PixelClock(display_io, head, &pending->clock)) {
        return false;
    }
    if (!output_change || phase == 1) {
        return true;
    }
    if (!runGm206TmdsScript(image, size, pending->scripts.on[phase == 4], &pending->target, firmware_io)) {
        return false;
    }
    if (phase == 4) {
        return true;
    }

    unsigned sor_clock = 0x612300 + pending->target.sor * 0x800;
    if (pending->dp.rate) {
        unsigned offset = head * 0x800;
        return setDisplayClockBits(display_io, 0x612200 + offset, 0xf, 0) &&
            setDisplayClockBits(display_io, 0x616620 + offset, 0xffff, pending->dp.horizontal) &&
            setDisplayClockBits(display_io, 0x616624 + offset, 0xffffff, pending->dp.vertical) &&
            setDisplayClockBits(display_io, 0x616610 + offset, 0x0800003f, 0x08000000 | pending->dp.watermark) &&
            setDisplayClockBits(display_io, sor_clock, 0x707, 0);
    }
    return setDisplayClockBits(display_io, 0x612200 + head * 0x800, 0xf, 0) &&
        setDisplayClockBits(display_io, sor_clock, 0x7c0000, 0x0a << 18) &&
        setDisplayClockBits(display_io, sor_clock, 0x707, 0);
}

bool waitGm206TmdsUpdate(const struct Gm206HdmiIo* io, const struct NvidiaRegisters* notifier,
    const struct NvidiaPostIo* firmware_io, const uint8_t* image, unsigned size, unsigned head,
    const struct Gm206TmdsMode* armed, const struct Gm206TmdsMode* pending)
{
    if (!io || !io->registers.read32 || !io->write32 || !io->delay || io->registers.size < 0x612008 ||
        !notifier || notifier->size < 4 || !notifier->read32 || head >= NVIDIA_MAX_HEADS ||
        ((armed || pending) && (!firmware_io || !image || !size)) || (armed && armed->target.head != head) ||
        (pending && pending->target.head != head)) {
        return false;
    }

    void* ctx = io->registers.context;
    uint32_t resources = io->registers.read32(ctx, 0x612004);
    if (resources == UINT32_MAX || !(resources & (1u << head))) {
        return false;
    }

    for (unsigned poll = 0; poll < 40000; ++poll) {
        uint32_t status = io->registers.read32(ctx, 0x6100ac);
        if ((status & 0x100) || (io->registers.read32(ctx, 0x61009c) & 1)) {
            return false;
        }
        unsigned phase = status & 7;
        if (phase) {
            if (phase & (phase - 1)) {
                return false;
            }
            uint32_t events = 0;
            for (unsigned i = 0; i < NVIDIA_MAX_HEADS; ++i) {
                if (resources & (1u << i)) {
                    uint32_t flags = io->registers.read32(ctx, 0x6101d4 + i * 0x800);
                    if (flags == UINT32_MAX || (i != head && flags)) {
                        return false;
                    }
                    if (i == head) {
                        events = flags;
                    }
                }
            }

            io->write32(ctx, 0x6100ac, phase);
            if (!runGm206TmdsPhase(image, size, firmware_io, io, head, phase, events, armed, pending)) {
                return false;
            }
            io->write32(ctx, 0x6101d4 + head * 0x800, 0);
            io->write32(ctx, 0x6101d0, 0x80000000);
        } else {
            uint32_t completion = notifier->read32(notifier->context, 0);
            if (completion == UINT32_MAX || (completion & 1)) {
                return completion != UINT32_MAX;
            }
            io->delay(io->timer, 50);
        }
    }
    return false;
}

bool findG84TmdsScripts(const uint8_t* image, unsigned size, unsigned table, const struct G84Output* output,
    unsigned head, uint32_t hz, struct NvidiaTmdsScripts* scripts)
{
    if (!output || !scripts || head > 1 || output->sor > 3 || !(output->heads & (1u << head))) {
        return false;
    }

    struct NvidiaTmdsScripts result;
    if (!findNvidiaTmdsScripts(image, size, table, 1u << output->sor, output->link, output->link == 2 ? 2 : 1,
            head, hz, &result) ||
        !runG84TmdsScript(image, size, result.init, output->sor, NULL) ||
        !runG84TmdsScript(image, size, result.on[0], output->sor, NULL) ||
        !runG84TmdsScript(image, size, result.on[1], output->sor, NULL)) {
        return false;
    }

    *scripts = result;
    return true;
}
