/* SPDX-License-Identifier: MPL-2.0 */
#include "post.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct Bus {
    struct {
        uint32_t reg, value;
    } words[512];
    unsigned count, writes;
    uint8_t cr[256], selector, misc;
    bool stuck, trace;
    struct {
        char op;
        uint32_t reg, value;
    } events[64];
    unsigned events_count;
};

static void event(struct Bus* bus, char op, uint32_t reg, uint32_t value)
{
    if (bus->trace) {
        unsigned i = bus->events_count++;
        assert(i < 64);
        bus->events[i].op = op;
        bus->events[i].reg = reg;
        bus->events[i].value = value;
    }
}

static uint32_t readReg(void* context, uint32_t reg)
{
    struct Bus* bus = context;
    for (unsigned i = 0; i < bus->count; ++i) {
        if (bus->words[i].reg == reg) {
            return bus->words[i].value;
        }
    }
    return 0;
}

static void writeReg(void* context, uint32_t reg, uint32_t value)
{
    struct Bus* bus = context;
    event(bus, 'W', reg, value);
    ++bus->writes;
    unsigned i = 0;
    while (i < bus->count && bus->words[i].reg != reg) {
        ++i;
    }
    if (i == bus->count) {
        assert(i < sizeof(bus->words) / sizeof(bus->words[0]));
        ++bus->count;
    }
    bus->words[i].reg = reg;
    bus->words[i].value = value;
}

static uint8_t readByte(void* context, uint32_t reg)
{
    struct Bus* bus = context;
    assert(reg == 0x6013d4 || reg == 0x6013d5 || reg == 0x6013c3);
    uint8_t value = reg == 0x6013c3 ? bus->misc : reg == 0x6013d4 ? bus->selector : bus->cr[bus->selector];
    event(bus, 'r', reg, value);
    return value;
}

static void writeByte(void* context, uint32_t reg, uint8_t value)
{
    struct Bus* bus = context;
    event(bus, 'w', reg, value);
    if (reg == 0x6013d4) {
        if (!bus->stuck) {
            bus->selector = value;
        }
    } else if (reg == 0x6013d5) {
        bus->cr[bus->selector] = value;
    } else {
        assert(reg == 0x6013c3);
        bus->misc = value;
    }
}

static void delay(void* context, unsigned us)
{
    event(context, 'D', 0, us);
}

static void testVga(uint8_t* image, unsigned size, const struct NvidiaPostIo* io, struct Bus* bus)
{
    bus->selector = 0x88;
    bus->cr[0] = 0x5f;
    bus->cr[0x1a] = 0x21;
    uint8_t horizontal = 0, repaint = 0;
    assert(readG84BootCrtc(io, &horizontal, &repaint));
    assert(horizontal == 0x5f && repaint == 0x21 && bus->selector == 0x88);
    bus->stuck = true;
    assert(!readG84BootCrtc(io, &horizontal, &repaint) && bus->selector == 0x88);
    bus->stuck = false;

    const uint8_t script[] = {0x69, 0xc3, 3, 0xf0, 1, 0x53, 0x3f, 0x57, 0x71};
    memcpy(image + 80, script, sizeof(script));
    image[46] = 0;
    bus->misc = 0x90;
    bus->trace = true;
    unsigned failure;
    assert(runG84Post(image, size, 0, io, &failure));

    const uint32_t registers[] = {0x6013d4, 0x6013d5, 0x614100, 0xe18c, 0x614900, 0x200, 0, 0xe18c, 0x200, 0x614100,
        0x614900, 0, 0x614100, 0x614900, 0x6013c3, 0x6013c3, 0x6013d4, 0x6013d5};
    const uint32_t values[] = {0x3f, 0x57, 0x800000, 0x20000, 0x800000, 0, 10000, 0, 0x40000000, 0x800018, 0x800018,
        10000, 0x10000018, 0x10000018, 0x90, 0x91, 0x3f, 0x57};
    const char operations[] = "wwWWWWDWWWWDWWrwww";
    assert(bus->events_count == sizeof(operations) - 1);
    for (unsigned i = 0; i < bus->events_count; ++i) {
        assert(bus->events[i].op == operations[i] && bus->events[i].reg == registers[i] &&
            bus->events[i].value == values[i]);
    }
    bus->events_count = 0;
    image[82] = 0x1f;
    assert(!runG84Post(image, size, 0, io, &failure) && failure == 80 && !bus->events_count);
    bus->trace = false;
}

static void testBootClock(const struct NvidiaPostIo* io, struct Bus* bus)
{
    uint8_t image[256] = {0};
    const uint8_t bit[] = {0xff, 0xb8, 'B', 'I', 'T', 0, 0, 1, 12, 6, 3, 0};
    const uint8_t tokens[] = {'I', 1, 2, 0, 32, 0, 'M', 1, 5, 0, 40, 0, 'C', 1, 10, 0, 48, 0};
    const uint8_t write[] = {0x7a, 8, 0x40, 0, 0, 0xfe, 0xff, 0xff, 0xff};
    const uint8_t pll[] = {0x4a, 0xd4, 3, 0x88, 1, 0, 2, 8, 0x40, 0, 0};
    const uint8_t frequencies[] = {0x60, 0xae, 0x0a, 0, 0xd0, 0xdd, 0x06, 0};
    const uint8_t header[] = {0x21, 4, 35, 1};
    const uint8_t vco[] = {8, 0x40, 0, 0, 0x26, 2, 0x4c, 4};
    const uint8_t inputs[] = {14, 0, 0, 0, 75, 0, 0, 0};
    const uint8_t divisors[] = {8, 255, 1, 255, 1, 1, 1, 1, 0, 7, 3};
    const uint8_t reference[] = {0xe0, 0xa5, 1, 0};

    memcpy(image, bit, sizeof(bit));
    memcpy(image + 12, tokens, sizeof(tokens));
    image[32] = 64;
    image[42] = 1;
    image[56] = 160;
    image[64] = 80;
    memcpy(image + 80, write, sizeof(write));
    memcpy(image + 89, pll, sizeof(pll));
    memcpy(image + 100, frequencies, sizeof(frequencies));
    image[108] = 0x71;

    memcpy(image + 160, header, sizeof(header));
    memcpy(image + 164, vco, sizeof(vco));
    memcpy(image + 176, inputs, sizeof(inputs));
    memcpy(image + 184, divisors, sizeof(divisors));
    memcpy(image + 195, reference, sizeof(reference));
    for (unsigned i = 0; i < 11; ++i) {
        image[11] -= image[i];
    }
    unsigned failure;
    assert(runG84Post(image, sizeof(image), 0, io, &failure));
    assert(readReg(bus, 0x4008) == 0xfe18fffe && readReg(bus, 0x400c) == 0x0d02);
    bus->cr[0x88] = 1;
    assert(runG84Post(image, sizeof(image), 0, io, &failure));
    assert(readReg(bus, 0x4008) == 0xfe59fffe && readReg(bus, 0x400c) == 0x1903);

    // Reject an invalid alternate frequency before touching any register.
    bus->cr[0x88] = 0;
    image[107] = 255;
    bus->writes = 0;
    assert(!runG84Post(image, sizeof(image), 0, io, &failure));
    assert(failure == 89 && bus->writes == 0);
}

static void testGpio(uint8_t* image, unsigned size, const struct NvidiaPostIo* io, struct Bus* bus)
{
    // Two active lines use different register banks. The middle entry is unused.
    const uint8_t table[] = {0x40, 4, 3, 4, 7, 1, 0, 0x1c, 8, 0xff, 0, 0, 31, 2, 0, 0x63};
    image[0x36] = 144;
    image[144] = 0x40;
    image[145] = 12;
    image[150] = 0xcb;
    image[151] = 0xbd;
    image[152] = 0xdc;
    image[153] = 0x4e;
    image[154] = 164;
    memcpy(image + 164, table, sizeof(table));
    image[80] = 0x8e;
    image[81] = 0x71;
    image[46] = 0;

    writeReg(bus, 0xe104, UINT32_MAX);
    writeReg(bus, 0xe28c, UINT32_MAX);
    bus->writes = 0;
    unsigned failure;
    assert(runG84Post(image, size, 0, io, &failure));
    assert(bus->writes == 4);
    assert(readReg(bus, 0xe104) == 0xdfffffff && readReg(bus, 0xe100) == 0x00800000);
    assert(readReg(bus, 0xe284) == 0x10000000 && readReg(bus, 0xe28c) == 0x7fffffff);

    bus->writes = 0;
    image[166] = 250;
    assert(!runG84Post(image, size, 0, io, &failure));
    assert(failure == 80 && !bus->writes);
}

static void testTmds(void)
{
    // A TV entry precedes the two digital outputs. Only the selected SOR may be written.
    uint8_t image[160] = {[8] = 0x20,
        5,
        2,
        3,
        10,
        24,
        0,
        40,
        0,
        56,
        0,
        [24] = 1,
        0,
        3,
        3,
        [40] = 2,
        0,
        1,
        3,
        0,
        1,
        90,
        0,
        0,
        0,
        1,
        0,
        76,
        0,
        0,
        0,
        [56] = 2,
        0,
        2,
        3,
        0,
        1,
        90,
        0,
        0,
        0,
        1,
        0,
        76,
        0,
        0,
        0,
        [76] = 0xa0,
        0x0f,
        110,
        0,
        0,
        0,
        120,
        0,
        [90] = 0x5b,
        96,
        0,
        0x71,
        [96] = 0x58,
        0x40,
        0xc0,
        0x61,
        0x40,
        1,
        9,
        0,
        0,
        0,
        0x71,
        [110] = 0x71,
        [120] = 0x6e,
        0x14,
        0xc0,
        0x61,
        0x40,
        0xff,
        0xff,
        0xbf,
        0xff,
        0,
        0,
        0x40,
        0,
        0x71};
    struct Bus bus = {0};
    struct NvidiaPostIo io = {.context = &bus, .read = readReg, .write = writeReg};
    for (unsigned sor = 0; sor < 2; ++sor) {
        struct G84Output out = {.sor = sor, .heads = 3, .link = 3};
        struct NvidiaTmdsScripts scripts;
        assert(findG84TmdsScripts(image, sizeof(image), 8, &out, 1, 40000000, &scripts));
        assert(scripts.on[0] == 110);
        assert(findG84TmdsScripts(image, sizeof(image), 8, &out, 0, 25191964, &scripts));
        assert(scripts.init == 90 && scripts.on[0] == 120 && !scripts.on[1]);
        assert(runG84TmdsScript(image, sizeof(image), scripts.init, sor, &io));
        assert(runG84TmdsScript(image, sizeof(image), scripts.on[0], sor, &io));
        assert(readReg(&bus, 0x61c040 + sor * 0x800) == 9);
        assert(readReg(&bus, 0x61c014 + sor * 0x800) == 0x400000);
    }

    struct NvidiaTmdsScripts scripts;
    struct G84Output out = {.sor = 0, .heads = 3, .link = 3};
    // GM206 display tables match the physical pad and head before the
    // transmitter is assigned. Version 0x22 also distinguishes the links.
    image[8] = 0x22;
    image[42] = 0x44;
    image[43] = 8;
    image[48] = 111;
    assert(findNvidiaTmdsScripts(image, sizeof(image), 8, 4, 1, 1, 3, 40000000, &scripts));
    assert(scripts.on[0] == 110 && scripts.off[0] == 111 && !scripts.off[1]);
    assert(findNvidiaTmdsScripts(image, sizeof(image), 8, 4, 1, 1, 3, 39999999, &scripts));
    assert(scripts.on[0] == 120);
    assert(!findNvidiaTmdsScripts(image, sizeof(image), 8, 1, 1, 1, 3, 40000000, &scripts));
    assert(!findNvidiaTmdsScripts(image, sizeof(image), 8, 4, 2, 1, 3, 40000000, &scripts));
    assert(!findNvidiaTmdsScripts(image, sizeof(image), 8, 4, 1, 1, 2, 40000000, &scripts));
    image[42] = 0x84; // Physical pad B routed to transmitter A.
    assert(findNvidiaTmdsScripts(image, sizeof(image), 8, 4, 2, 1, 3, 40000000, &scripts));
    assert(!findNvidiaTmdsScripts(image, sizeof(image), 8, 4, 2, 2, 3, 40000000, &scripts));
    image[50] = 2;
    assert(findNvidiaTmdsScripts(image, sizeof(image), 8, 4, 2, 2, 3, 40000000, &scripts));
    image[8] = 0x20;
    image[42] = 1;
    image[43] = 3;
    image[40] = 1;
    assert(!findG84TmdsScripts(image, sizeof(image), 8, &out, 0, 25191964, &scripts));
    unsigned writes = bus.writes;
    image[106] = 0x8e; // A GPIO opcode in an encoder subroutine must fail before the first write.
    assert(!runG84TmdsScript(image, sizeof(image), 90, 0, &io) && bus.writes == writes);
    image[106] = 0x71;
    image[100] = 0; // An absolute address must never escape the SOR bank.
    assert(!runG84TmdsScript(image, sizeof(image), 90, 0, &io) && bus.writes == writes);
}

static void testGm206Tmds(void)
{
    uint8_t image[] = {
        [4] = 0x75, 0,                                // CONDITION
        0x48, 0, 0x66, 0x61, 0x80, 3, 0, 0, 0,       // OR_REG relative to the head
        0x72,                                         // RESUME
        0x5b, 32, 0, 0x71,                            // CALL, DONE
        [32] = 0x47, 0, 0xc1, 0x61, 0x60, 1, 0, 0, 0, // ANDN_REG relative to SOR and link
        0x52, 0x9d, 0xdf, 0x20, 0x71,
        [64] = 0, 0xc1, 0x61, 0x40, 4, 0, 0, 0, 4, 0, 0, 0};
    struct Bus bus = {0};
    struct NvidiaPostIo io = {&bus, readReg, writeReg, readByte, writeByte, delay, &bus};
    struct Gm206ScriptTarget target = {.head = 2, .sor = 1, .link = 2, .conditions = 64};

    writeReg(&bus, 0x61c900, 4);
    writeReg(&bus, 0x61c980, 7);
    unsigned writes = bus.writes;
    assert(runGm206TmdsScript(image, sizeof(image), 4, &target, NULL));
    assert(bus.writes == writes);
    assert(runGm206TmdsScript(image, sizeof(image), 4, &target, &io));
    assert(readReg(&bus, 0x617600) == 3 && readReg(&bus, 0x61c980) == 6);
    assert(bus.cr[0x9d] == 0x20 && readReg(&bus, 0x616600) == 0);

    writeReg(&bus, 0x61c900, 0);
    writeReg(&bus, 0x617600, 0);
    assert(runGm206TmdsScript(image, sizeof(image), 4, &target, &io));
    assert(readReg(&bus, 0x617600) == 0);
    writes = bus.writes;
    image[36] = 0x20; // Link-relative register access requires a transmitter.
    assert(!runGm206TmdsScript(image, sizeof(image), 4, &target, &io));
    assert(bus.writes == writes);
}

static void testGm206Supervisor(void)
{
    // Each stage leaves a different bit in the per-head firmware register.
    const uint8_t image[] = {0,
        0x48, 0, 0x66, 0x61, 0x80, 1, 0, 0, 0, 0x71,
        0x48, 0, 0x66, 0x61, 0x80, 2, 0, 0, 0, 0x71,
        0x48, 0, 0x66, 0x61, 0x80, 4, 0, 0, 0, 0x71,
        0x48, 0, 0x66, 0x61, 0x80, 8, 0, 0, 0, 0x71};
    struct Bus bus = {0};
    struct NvidiaPostIo firmware = {&bus, readReg, writeReg, readByte, writeByte, delay, &bus};
    struct Gm206HdmiIo display = {.registers = {&bus, 0x700000, readReg}, .write32 = writeReg};
    struct Gm206TmdsMode mode = {.target = {.head = 0, .sor = 1, .link = 1},
        .scripts = {.off = {1, 11}, .on = {21, 31}},
        .clock = {.reg = 0x614140, .m = 1, .n = 43, .p = 8, .fraction = 4096}};

    assert(!runGm206TmdsPhase(image, sizeof(image), &firmware, &display, 1, 1, 0x11000, &mode, &mode));
    assert(runGm206TmdsPhase(image, sizeof(image), &firmware, &display, 0, 1, 0x1000, NULL, &mode));
    assert(!bus.writes);
    assert(runGm206TmdsPhase(image, sizeof(image), &firmware, &display, 0, 1, 0x1000, &mode, &mode));
    assert(readReg(&bus, 0x616600) == 1);
    writeReg(&bus, 0x612200, 0x23);
    writeReg(&bus, 0x612b00, 0x80000707);
    bus.trace = true;
    assert(runGm206TmdsPhase(image, sizeof(image), &firmware, &display, 0, 2, 0x11000, &mode, &mode));
    assert(bus.events_count == 8);
    assert(bus.events[0].reg == 0x616600 && bus.events[0].value == 3);
    assert(bus.events[1].reg == 0x61414c && bus.events[2].value == 0x082b01 && bus.events[3].value == 0x10000000);
    assert(bus.events[4].reg == 0x616600 && bus.events[4].value == 7);
    assert(readReg(&bus, 0x612200) == 0x20 && readReg(&bus, 0x612b00) == 0x80280000);
    assert(runGm206TmdsPhase(image, sizeof(image), &firmware, &display, 0, 4, 0x1000, &mode, &mode));
    assert(readReg(&bus, 0x616600) == 15);
    unsigned writes = bus.writes;
    assert(runGm206TmdsPhase(image, sizeof(image), &firmware, &display, 0, 2, 0x11000, &mode, NULL));
    assert(bus.writes == writes + 1);
    assert(runGm206TmdsPhase(image, sizeof(image), &firmware, &display, 0, 4, 0x1000, &mode, NULL));
    assert(bus.writes == writes + 1);
}

struct UpdateBus {
    struct Bus bus;
    unsigned phase, acks, polls;
    uint32_t completion;
};

static uint32_t readUpdate(void* context, uint32_t reg)
{
    struct UpdateBus* update = context;
    return reg == 0x6100ac ? update->phase : readReg(&update->bus, reg);
}

static void writeUpdate(void* context, uint32_t reg, uint32_t value)
{
    struct UpdateBus* update = context;
    if (reg == 0x6100ac) {
        assert(value == update->phase);
        ++update->acks;
    }
    if (reg == 0x6101d0) {
        assert(value == 0x80000000 && update->acks);
        update->phase <<= 1;
        if (update->phase == 8) {
            update->phase = 0;
            update->completion = 0xcafe0001;
        }
    }
    writeReg(&update->bus, reg, value);
}

static uint32_t readCompletion(void* context, uint32_t offset)
{
    struct UpdateBus* update = context;
    assert(offset == 0);
    return update->completion;
}

static void delayUpdate(void* context, unsigned us)
{
    struct UpdateBus* update = context;
    assert(us == 50);
    ++update->polls;
}

static void testUpdate(void)
{
    struct UpdateBus update = {.phase = 1};
    struct NvidiaRegisters notifier = {&update, 4, readCompletion};
    struct Gm206HdmiIo display = {.registers = {&update, 0x700000, readUpdate},
        .write32 = writeUpdate, .timer = &update, .delay = delayUpdate};
    writeReg(&update.bus, 0x612004, 3);
    writeReg(&update.bus, 0x6109d4, 0x1000);
    assert(!waitGm206TmdsUpdate(&display, &notifier, NULL, NULL, 0, 0, NULL, NULL));
    assert(update.acks == 0 && readReg(&update.bus, 0x6109d4) == 0x1000);
    writeReg(&update.bus, 0x6109d4, 0);
    assert(waitGm206TmdsUpdate(&display, &notifier, NULL, NULL, 0, 0, NULL, NULL));
    assert(update.acks == 3 && update.polls == 0);
    update.completion = 0;
    assert(!waitGm206TmdsUpdate(&display, &notifier, NULL, NULL, 0, 0, NULL, NULL));
    assert(update.polls == 40000);
    update.completion = UINT32_MAX;
    assert(!waitGm206TmdsUpdate(&display, &notifier, NULL, NULL, 0, 0, NULL, NULL));
    update.completion = 1;
    writeReg(&update.bus, 0x61009c, 1);
    assert(!waitGm206TmdsUpdate(&display, &notifier, NULL, NULL, 0, 0, NULL, NULL));
}

int main(int argc, char** argv)
{
    testUpdate();
    testGm206Supervisor();
    testGm206Tmds();
    testTmds();
    struct Bus bus = {0};
    struct NvidiaPostIo io = {&bus, readReg, writeReg, readByte, writeByte, delay, &bus};
    unsigned failure = 0;
    /* BIT I/M directory, script table, MMIO condition, main, subroutine and final script. */
    uint8_t image[192] = {
        0xff,
        0xb8,
        'B',
        'I',
        'T',
        0,
        0,
        1,
        12,
        6,
        2,
        0,
        'I',
        1,
        16,
        0,
        32,
        0,
        'M',
        1,
        5,
        0,
        48,
        0,
        [32] = 56,
        [38] = 68,
        [46] = 124,
        [50] = 1,
        [56] = 80,
        0,
        0,
        0,
        112,
        0,
        [68] = 0x14,
        0,
        0,
        0,
        1,
        0,
        0,
        0,
        1,
        0,
        0,
        0,
        [80] = 0x75,
        0,
        0x6b,
        2,
        0x38,
        0x33,
        3,
        0x6b,
        2,
        0x36,
        0x72,
        0x71,
        [112] = 0x7a,
        0x10,
        0,
        0,
        0,
        0x12,
        0,
        0,
        0,
        0x71,
        [124] = 0x90,
        0x10,
        0,
        0,
        0,
        0x18,
        0,
        0,
        0,
        0x71,
    };
    for (unsigned i = 0; i < 11; ++i) {
        image[11] -= image[i];
    }
    assert(runG84Post(image, sizeof(image), 0, &io, &failure));
    assert(bus.writes == 4 && readReg(&bus, 0x18) == 0x12);
    writeReg(&bus, 0x14, 1);
    bus.writes = 0;
    assert(runG84Post(image, sizeof(image), 0, &io, &failure));
    assert(bus.writes == 2);
    /* An invalid final script must be found before even the first MMIO write. */
    image[124] = 0x58;
    image[129] = 255;
    bus.writes = 0;
    assert(!runG84Post(image, sizeof(image), 0, &io, &failure));
    assert(bus.writes == 0 && failure == 124);
    image[124] = 0x71;
    image[112] = 0x6b;
    image[113] = 2;
    assert(!runG84Post(image, sizeof(image), 0, &io, &failure));
    assert(bus.writes == 0 && failure == 112);

    testVga(image, sizeof(image), &io, &bus);
    testGpio(image, sizeof(image), &io, &bus);
    testBootClock(&io, &bus);

    if (argc == 2) {
        static uint8_t rom[G84_PROM_SIZE];
        FILE* file = fopen(argv[1], "rb");
        assert(file);
        unsigned size = fread(rom, 1, sizeof(rom), file);
        assert(size && !ferror(file) && fgetc(file) == EOF);
        fclose(file);
        for (unsigned strap = 0; strap < 16; ++strap) {
            memset(&bus, 0, sizeof(bus));
            writeReg(&bus, 0x101000, strap << 2);
            if (!runG84Post(rom, size, strap, &io, &failure)) {
                fprintf(stderr, "strap %u: failed at %#x\n", strap, failure);
                return 1;
            }
            printf("strap %u: %u MMIO writes; 0x1008a0 = %08x\n", strap, bus.writes - 1, readReg(&bus, 0x1008a0));
        }
    }
    return 0;
}
