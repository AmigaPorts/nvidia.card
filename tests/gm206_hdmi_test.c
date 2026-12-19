/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206.h"
#include "gm206_dp.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

enum {
    gpio = 0xd014 + 8 * 0x20,
    pad = 0xd970 + 2 * 0x50
};

struct Monitor {
    unsigned level, bytes, bit, received;
    bool started, reading, slave_low, nack, hold_clock;
    uint8_t address, offset, segment;
    uint8_t data[512];
    uint32_t drive, mode, power;
    unsigned delays;
};

static uint32_t read32(void* context, uint32_t reg)
{
    struct Monitor* m = context;
    switch (reg) {
        case 0:
            return 0x126010a1;
        case pad:
            return m->mode;
        case pad + 12:
            return m->power;
        case gpio:
            return m->drive | ((m->level & 1) && !m->hold_clock ? 0x10 : 0) |
                ((m->level & 2) && !m->slave_low ? 0x20 : 0);
        default:
            assert(0);
            return 0;
    }
}

static void write32(void* context, uint32_t reg, uint32_t value)
{
    struct Monitor* m = context;
    if (reg == pad) {
        m->mode = value;
        return;
    }
    if (reg == pad + 12) {
        m->power = value;
        return;
    }
    assert(reg == gpio);
    unsigned old = m->level;
    m->drive = value & ~0x30u;
    m->level = value & 3;
    if (old == 3 && m->level == 1) {
        m->started = true;
        m->reading = false;
        m->bit = m->bytes = m->received = 0;
    } else if (old == 1 && m->level == 3) {
        m->started = false;
    }
    if (!(old & 1) && (m->level & 1) && m->started) {
        m->slave_low = false;
        if (m->bit == 8) {
            if (!m->reading) {
                unsigned v = m->received;
                m->slave_low = !m->nack;
                if (!m->bytes) {
                    assert(v == 0x60 || v == 0xa0 || v == 0xa1);
                    m->address = v;
                    m->reading = v == 0xa1;
                } else if (m->address == 0x60) {
                    m->segment = v;
                } else {
                    m->offset = v;
                }
            } else {
                ++m->offset;
                if (m->level & 2) {
                    m->started = false;
                }
            }
            m->bit = m->received = 0;
            ++m->bytes;
        } else {
            if (m->reading) {
                unsigned index = 256 * m->segment + m->offset;
                assert(index < sizeof(m->data));
                m->slave_low = !(m->data[index] & (128 >> m->bit));
            }
            m->received = (m->received << 1) | ((m->level & 2) != 0);
            ++m->bit;
        }
    } else if (!(m->level & 1)) {
        m->slave_low = false;
    }
}

static void delay(void* context, unsigned us)
{
    struct Monitor* m = context;
    assert(us == 5 && m->delays < 40000);
    ++m->delays;
}

static void checksum(uint8_t* block)
{
    block[127] = 0;
    for (unsigned i = 0; i < 127; ++i) {
        block[127] -= block[i];
    }
}

static void testEdid(void)
{
    struct Monitor m = {.mode = 0x01000002, .power = 3, .drive = 3, .level = 3};
    memset(m.data + 1, 0xff, 6);
    m.data[18] = 1;
    m.data[19] = 4;
    m.data[20] = 0x80;
    m.data[126] = 3;
    checksum(m.data);

    for (unsigned block = 1; block <= 3; ++block) {
        m.data[block * 128] = 2;
        m.data[block * 128 + 1] = block;
        checksum(m.data + block * 128);
    }

    struct Gm206Hdmi port = {.drive = 8, .aux = 2};
    struct Gm206HdmiIo io = {{&m, 0x1000000, read32}, write32, &m, delay};
    uint8_t out[128];
    for (unsigned block = 0; block <= 3; ++block) {
        m.delays = m.segment = 0;
        assert(readGm206HdmiEdid(&io, &port, block, out));
        assert(!memcmp(out, m.data + block * 128, sizeof(out)));
        assert(m.mode == 0x01000002 && m.power == 3 && m.drive == 3);
    }

    uint8_t previous[128];
    memcpy(previous, out, sizeof(out));
    m.segment = 0;
    m.data[127] ^= 1;
    assert(!readGm206HdmiEdid(&io, &port, 0, out));
    assert(!memcmp(previous, out, sizeof(out)));

    for (unsigned failure = 0; failure < 2; ++failure) {
        m.nack = !failure;
        m.hold_clock = failure;
        m.delays = 0;
        assert(!readGm206HdmiEdid(&io, &port, 0, out));
        assert(m.mode == 0x01000002 && m.power == 3 && m.drive == 3);
        assert(!memcmp(previous, out, sizeof(out)));
        assert(m.delays < 2100);
    }
}

struct AuxMonitor {
    uint32_t regs[20];
    uint8_t data[128];
    unsigned offset, retries, stops, failure;
};

static uint32_t readAux(void* context, uint32_t reg)
{
    struct AuxMonitor* m = context;
    assert(reg >= 0xd930 && reg < 0xd980 && !(reg & 3));
    return m->regs[(reg - 0xd930) / 4];
}

static void writeAux(void* context, uint32_t reg, uint32_t value)
{
    struct AuxMonitor* m = context;
    assert(reg >= 0xd930 && reg < 0xd980 && !(reg & 3));
    if (reg != 0xd954) {
        m->regs[(reg - 0xd930) / 4] = value;
        return;
    }

    m->regs[9] = value & 0x100000 ? 0x1100000 : 0;
    if (!(value & 0x10000)) {
        return;
    }

    assert(m->regs[8] == 0x50 && m->regs[16] == 2 && m->regs[19] == 2 && !m->regs[14]);
    unsigned command = (value >> 12) & 15;
    m->regs[10] = 0x10000000;
    if (!command) {
        assert(value & 0x100);
        ++m->stops;
        return;
    }
    if (command == 4) {
        assert(!m->regs[0]);
        m->offset = 0;
        return;
    }

    assert(command == (m->offset == 112 ? 1u : 5u) && (value & 15) == 15);
    if (!m->offset && !m->retries++) {
        m->regs[10] |= 0x20000; // AUX DEFER
        return;
    }
    if (m->failure && m->offset == 64) {
        m->regs[10] |= m->failure;
        return;
    }
    m->regs[10] |= 16;
    for (unsigned i = 0; i < 4; ++i) {
        const uint8_t* p = m->data + m->offset;
        m->regs[i + 4] = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
        m->offset += 4;
    }
}

static void auxDelay(void* context, unsigned us)
{
    (void)context;
    assert(us == 400);
}

static void testAuxEdid(void)
{
    struct AuxMonitor m = {.regs = {[10] = 0x10000000, [14] = 0x10000, [16] = 0xc001, [19] = 3}};
    struct Gm206Hdmi port = {.native_dp = true};
    struct Gm206HdmiIo io = {{&m, 0x1000000, readAux}, writeAux, &m, auxDelay};
    memset(m.data + 1, 0xff, 6);
    m.data[18] = 1;
    m.data[20] = 0x80;
    checksum(m.data);

    uint8_t out[128] = {0};
    const unsigned errors[] = {0, 0x40000, 15, 0};
    for (unsigned i = 0; i < sizeof(errors) / sizeof(*errors); ++i) {
        m.failure = errors[i];
        m.retries = m.stops = 0;
        m.data[12] = i;
        checksum(m.data);
        assert(readGm206DpEdid(&io, &port, 0, out) == !m.failure);
        assert(!m.regs[9] && m.regs[14] == 0x10000 && m.regs[16] == 0xc001 && m.regs[19] == 3);
        assert(m.retries == 2 && m.stops == !!m.failure);
        if (m.failure) {
            assert(!out[12]);
        } else {
            assert(!memcmp(out, m.data, sizeof(out)));
        }
    }
}

struct Rom {
    uint8_t bytes[1536];
    uint32_t selector, window, boot0;
    unsigned writes;
    bool shadow_only;
};

static uint32_t readRomReg(void* context, uint32_t reg)
{
    struct Rom* rom = context;
    switch (reg) {
        case 0:
            return rom->boot0;
        case 0x088050:
            return rom->selector;
        case 0x021c04:
            return 0;
        case 0x619f04:
            return (0x1234 << 8) | 9;
        case 0x1700:
            return rom->window;
    }

    unsigned index;
    if (reg >= 0x300000 && reg < 0x300000 + sizeof(rom->bytes)) {
        if (rom->shadow_only || (rom->selector & 1)) {
            return UINT32_MAX;
        }
        index = reg - 0x300000;
    } else {
        assert(reg >= 0x700000 && reg < 0x700000 + sizeof(rom->bytes) && rom->window == 0x1234);
        index = reg - 0x700000;
    }
    const uint8_t* b = rom->bytes + index;
    return b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static void writeRomReg(void* context, uint32_t reg, uint32_t value)
{
    struct Rom* rom = context;
    ++rom->writes;
    if (reg == 0x088050) {
        rom->selector = value;
    } else {
        assert(reg == 0x1700);
        rom->window = value;
    }
}

static void testRom(void)
{
    struct Rom rom = {.bytes = {0x55, 0xaa, 1}, .boot0 = 0x126010a1, .window = 7, .selector = 0xa5};
    rom.bytes[0x18] = 0x40;
    memcpy(rom.bytes + 0x40, "PCIR", 4);
    rom.bytes[0x44] = 0xde;
    rom.bytes[0x45] = 0x10;
    for (unsigned i = 0; i < 511; ++i) {
        rom.bytes[511] -= rom.bytes[i];
    }
    struct Gm206HdmiIo io = {{&rom, 0x1000000, readRomReg}, writeRomReg, NULL, NULL};
    uint8_t out[512];

    for (unsigned shadow = 0; shadow < 2; ++shadow) {
        rom.shadow_only = shadow;
        rom.writes = 0;
        assert(copyGm206LegacyRom(&io, out, sizeof(out)) == sizeof(out));
        assert(!memcmp(out, rom.bytes, sizeof(out)));
        assert(rom.selector == 0xa5 && rom.window == 7 && rom.writes == (shadow ? 4u : 2u));
    }

    // The EFI PCI header says LAST, while its NVIDIA extension describes
    // a third data image. Both the PROM and the PRAMIN source must retain it.
    rom.bytes[0x4a] = 0x18;
    rom.bytes[0x50] = 1;
    rom.bytes[511] -= 0x19;
    uint8_t* efi = rom.bytes + 512;
    memcpy(efi, rom.bytes, 512);
    efi[0x54] = 3;
    efi[0x55] = 0x80;
    memcpy(efi + 0x60, "NPDE", 4);
    efi[0x68] = 1;
    uint8_t* data = efi + 512;
    memcpy(data, rom.bytes, 512);
    data[0x54] = 0xe0;
    data[0x55] = 0x80;

    uint8_t chain[sizeof(rom.bytes)];
    for (unsigned shadow = 0; shadow < 2; ++shadow) {
        rom.shadow_only = shadow;
        assert(copyGm206FirmwareRom(&io, chain, sizeof(chain)) == sizeof(chain));
        assert(!memcmp(chain, rom.bytes, sizeof(chain)));
        assert(!copyGm206FirmwareRom(&io, chain, sizeof(chain) - 1));
        assert(rom.selector == 0xa5 && rom.window == 7);
    }

    rom.bytes[511] ^= 1;
    assert(!copyGm206LegacyRom(&io, out, sizeof(out)));
    assert(rom.selector == 0xa5 && rom.window == 7);
    rom.boot0 = 0x084000a1;
    rom.writes = 0;
    assert(!copyGm206LegacyRom(&io, out, sizeof(out)) && !rom.writes);
}

static void testRoute(void)
{
    uint8_t rom[512] = {0x55, 0xaa};
    rom[0x36] = 0x80;
    const uint8_t dcb[] = {0x41, 22, 3, 8, 0xc0, 0, 0xcb, 0xbd, 0xdc, 0x4e};
    memcpy(rom + 0x80, dcb, sizeof(dcb));
    rom[0x94] = 0xe0;
    const uint8_t entries[] = {
        0x12, 0x0f, 0, 4, 0x10, 0, 2, 0,
        0x12, 0x1f, 0, 4, 0x10, 0, 2, 0,
        0x0e, 0, 0, 0, 0, 0, 0, 0};
    memcpy(rom + 0x96, entries, sizeof(entries));
    const uint8_t ccb[] = {0x41, 4, 2, 4, 0, 0, 0, 0, 0x48, 0, 0, 0};
    memcpy(rom + 0xc0, ccb, sizeof(ccb));
    const uint8_t connectors[] = {0x40, 4, 2, 4, 0x31, 0, 0, 0, 0x61, 0, 0, 0};
    memcpy(rom + 0xe0, connectors, sizeof(connectors));

    struct Gm206Hdmi port;
    assert(findGm206Hdmi(rom, sizeof(rom), 0, &port));
    assert(port.connector == 1 && port.heads == 15 && port.pads == 4 && port.links == 1);
    assert(port.drive == 8 && port.aux == 2);
    assert(!findGm206Hdmi(rom, sizeof(rom), 1, &port));
    assert(!findGm206Hdmi(rom, 0xeb, 0, &port));
    assert(findGm206Port(rom, sizeof(rom), 0, &port) && port.type == 0x31 && !port.native_dp);
    assert(findGm206Port(rom, sizeof(rom), 1, &port) && port.type == 0x61 && !port.native_dp);
    rom[0xe8] = 0x46;
    assert(!findGm206Hdmi(rom, sizeof(rom), 0, &port));
    assert(findGm206Port(rom, sizeof(rom), 1, &port) && !port.native_dp);
    rom[0x9e] = 0x16;
    rom[0xa4] = 0x40;
    rom[0xa5] = 4;
    assert(findGm206Port(rom, sizeof(rom), 1, &port) && port.native_dp && port.aux == 2);
    assert(port.lanes == 4 && port.rate == 20);
    rom[0xc8] = 0xe8;
    rom[0xc9] = 3;
    assert(!findGm206Port(rom, sizeof(rom), 1, &port));
    rom[0x8a] = 0xf0;
    const uint8_t gpio[] = {0x41, 4, 2, 5, 0x88, 7, 0, 0, 0, 0x13, 94, 0, 0, 0};
    memcpy(rom + 0xf0, gpio, sizeof(gpio));
    assert(gm206HotplugLines(rom, sizeof(rom)) == ((1u << 8) | (1u << 19)));
    assert(!gm206HotplugLines(rom, 0xfc));
}

int main(void)
{
    testRom();
    testRoute();
    testEdid();
    testAuxEdid();
    puts("GM206 HDMI routing, E-DDC reads, timeout and pin restoration passed");
    return 0;
}
