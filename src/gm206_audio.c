/* SPDX-License-Identifier: MIT */
/* Copyright 2011, 2012 Red Hat Inc. See COPYING.MIT.
 * HDMI packet and HDA ELD/presence programming adapted from Nouveau Linux
 * v6.12 disp/{gf119,gk104,gm200}.c and dispnv50/disp.c. See SOURCES.md. */
#include "gm206_audio.h"

static bool update(const struct Gm206HdmiIo* io, unsigned reg, uint32_t mask, uint32_t value)
{
    uint32_t previous = io->registers.read32(io->registers.context, reg);
    if (previous == UINT32_MAX) {
        return false;
    }

    io->write32(io->registers.context, reg, (previous & ~mask) | value);
    return true;
}

static bool valid(const struct Gm206HdmiIo* io, unsigned head, unsigned sor)
{
    return io && io->registers.read32 && io->write32 && head < NVIDIA_MAX_HEADS &&
        sor < GM206_MAX_SORS && io->registers.size >= 0x690114 + head * 0x400;
}

bool disableGm206Audio(const struct Gm206HdmiIo* io, unsigned head, unsigned sor, struct Gm206Audio* audio)
{
    if (!audio || !valid(io, head, sor)) {
        return false;
    }

    // First revoke the codec's ELD and presence, then stop HDMI packets. Do not
    // touch another display owner's head, or an output we never enabled.
    if (audio->present) {
        if (!update(io, 0x10ec10 + sor * 0x30 + head * 4, 0x80000003, 0x80000000)) {
            return false;
        }
        audio->present = false;
    }
    if (audio->enabled) {
        unsigned offset = head * 0x400;
        if (!update(io, 0x616798 + head * 0x800, 0x40000000, 0) ||
            !update(io, 0x690100 + offset, 1, 0) ||
            !update(io, 0x6900c0 + offset, 1, 0) ||
            !update(io, 0x690000 + offset, 1, 0)) {
            return false;
        }
        audio->enabled = false;
    }
    return true;
}

bool enableGm206Audio(const struct Gm206HdmiIo* io, unsigned head, unsigned sor,
    const struct NvidiaMode* mode, struct Gm206Audio* audio)
{
    if (!audio || !mode || !valid(io, head, sor) || audio->enabled || audio->present) {
        return false;
    }
    if (!audio->hdmi) {
        return true;
    }

    // GM206's single-link path uses an 8-bit RGB pixel and no scrambling.
    // Reserve the documented rekey/control-preamble slots before counting
    // 32-character audio packets. Avoid unsigned underflow on short blanking.
    if (mode->htotal < mode->width) {
        return false;
    }
    if (mode->htotal - mode->width < 74) {
        // Keep the existing video-only TMDS path for reduced blanking which
        // cannot accommodate the HDMI packet preamble. Do not assert PD/ELD.
        return true;
    }
    unsigned packets = (mode->htotal - mode->width - 74) / 32;
    if (packets > 31) {
        packets = 31;
    }

    unsigned offset = head * 0x400;
    if (!update(io, 0x6900c0 + offset, 1, 0)) {
        return false;
    }
    audio->enabled = true;
    io->write32(io->registers.context, 0x6900cc + offset, 0x10);
    if (!update(io, 0x6900c0 + offset, 1, 1)) {
        goto fail;
    }
    io->write32(io->registers.context, 0x690080 + offset, 0x82000000);
    if (!update(io, 0x616798 + head * 0x800, 0x401f007f, 0x40000000 | packets << 16 | 56)) {
        goto fail;
    }

    // Unscaled RGB, no pixel repetition and no claimed CTA VIC/aspect ratio.
    // The programmable PC timings use default RGB quantization. The checksum
    // is the first subpacket byte; the header excludes it on this hardware.
    if (!update(io, 0x690100 + offset, 1, 0) || !update(io, 0x690000 + offset, 1, 0)) {
        goto fail;
    }
    io->write32(io->registers.context, 0x690008 + offset, 0x000d0282);
    io->write32(io->registers.context, 0x69000c + offset, 0x6f);
    io->write32(io->registers.context, 0x690010 + offset, 0);
    io->write32(io->registers.context, 0x690014 + offset, 0);
    io->write32(io->registers.context, 0x690018 + offset, 0);
    if (!update(io, 0x690000 + offset, 1, 1)) {
        goto fail;
    }
    if (!audio->audio || !packets) {
        return true;
    }

    uint32_t caps = io->registers.read32(io->registers.context, 0x08a15c);
    if (caps == UINT32_MAX) {
        goto fail;
    }
    if (!(caps & 0x40000000)) {
        caps = io->registers.read32(io->registers.context, 0x101034);
        if (caps == UINT32_MAX) {
            goto fail;
        }
    }
    if (!(caps & (1u << sor))) {
        return true;
    }
    if (!audio->eld_size || audio->eld_size > GM206_ELD_BYTES ||
        !update(io, 0x616548 + head * 0x800, 0x70, head << 4)) {
        goto fail;
    }

    unsigned slot = sor * 0x30 + head * 4;
    // Withdraw stale ELD before publishing the replacement. HDA receives its
    // normal unsolicited presence/ELD event; no inter-driver private API.
    if (!update(io, 0x10ec10 + slot, 0x80000003, 0x80000001)) {
        goto fail;
    }
    audio->present = true;
    for (unsigned i = 0; i < GM206_ELD_BYTES; ++i) {
        uint32_t byte = i < audio->eld_size ? audio->eld[i] : 0;
        io->write32(io->registers.context, 0x10ec00 + slot, i << 8 | byte);
    }
    if (!update(io, 0x10ec10 + slot, 0x80000002, 0x80000002)) {
        goto fail;
    }
    return true;

fail:
    disableGm206Audio(io, head, sor, audio);
    return false;
}
