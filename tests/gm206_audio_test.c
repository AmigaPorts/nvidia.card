/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "gm206_audio.h"

struct Mock {
    uint32_t registers[0x700000 / 4];
    unsigned writes, eld_writes, head, sor;
    unsigned fail;
    uint8_t eld[GM206_ELD_BYTES];
};

static uint32_t readReg(void* context, uint32_t reg)
{
    struct Mock* mock = context;
    assert(!(reg & 3) && reg < sizeof(mock->registers));
    return reg == mock->fail ? UINT32_MAX : mock->registers[reg / 4];
}

static void writeReg(void* context, uint32_t reg, uint32_t value)
{
    struct Mock* mock = context;
    assert(!(reg & 3) && reg < sizeof(mock->registers));
    ++mock->writes;
    unsigned slot = mock->sor * 0x30 + mock->head * 4;
    if (reg == 0x10ec00 + slot) {
        assert((mock->registers[(0x10ec10 + slot) / 4] & 3) == 1);
        assert((value >> 8) == mock->eld_writes);
        assert(mock->eld_writes < GM206_ELD_BYTES);
        mock->eld[mock->eld_writes++] = value;
    }
    if (reg == 0x10ec10 + slot && (value & 2)) {
        assert(mock->eld_writes == GM206_ELD_BYTES);
    }
    mock->registers[reg / 4] = value;
}

static void finishEdid(uint8_t* block)
{
    block[127] = 0;
    unsigned sum = 0;
    for (unsigned i = 0; i < 127; ++i) {
        sum += block[i];
    }
    block[127] = -sum;
}

static void fixture(uint8_t* edid)
{
    memset(edid, 0, 256);
    memset(edid + 1, 255, 6);
    edid[8] = 0x42;
    edid[9] = 0x43;
    edid[10] = 0x12;
    edid[11] = 0x34;
    edid[18] = 1;
    edid[19] = 4;
    edid[20] = 0x80;
    edid[57] = 0xfc;
    memcpy(edid + 59, "Test Display\n ", 13);
    edid[126] = 1;
    uint8_t cea[] = {2, 3, 20, 0x40, 0x23, 9, 15, 3,
        0x83, 1, 0, 0, 0x67, 3, 12, 0, 0x10, 0, 0x80, 0};
    memcpy(edid + 128, cea, sizeof(cea));
    finishEdid(edid);
    finishEdid(edid + 128);
}

int main(int argc, char** argv)
{
    uint8_t edid[256];
    fixture(edid);
    struct Gm206Audio audio;
    assert(readGm206AudioEdid(edid, sizeof(edid), &audio));
    assert(audio.hdmi && audio.audio && audio.eld_size == 36);
    assert(audio.eld[0] == 16 && audio.eld[2] == 8 && audio.eld[4] == 0x6c);
    assert(audio.eld[5] == 0x12 && audio.eld[7] == 1);
    assert(!memcmp(audio.eld + 16, edid + 8, 4));
    assert(!memcmp(audio.eld + 20, "Test Display", 12));
    assert(!memcmp(audio.eld + 32, "\x09\x0f\x03", 3));
    assert(!readGm206AudioEdid(edid, 128, &audio));
    edid[130] = 19;
    finishEdid(edid + 128);
    assert(!readGm206AudioEdid(edid, 256, &audio));
    fixture(edid);
    edid[133] ^= 1;
    assert(!readGm206AudioEdid(edid, 256, &audio));
    fixture(edid);
    edid[126] = 0;
    finishEdid(edid);
    assert(readGm206AudioEdid(edid, 128, &audio) && !audio.hdmi && !audio.audio);
    fixture(edid);
    assert(readGm206AudioEdid(edid, 256, &audio));

    static struct Mock mock;
    struct Gm206HdmiIo io = {.registers = {&mock, sizeof(mock.registers), readReg}, .write32 = writeReg};
    struct NvidiaMode mode = {.width = 1920, .htotal = 2200};
    for (unsigned head = 0; head < NVIDIA_MAX_HEADS; ++head) {
        for (unsigned sor = 0; sor < GM206_MAX_SORS; ++sor) {
            memset(&mock, 0, sizeof(mock));
            mock.head = head;
            mock.sor = sor;
            mock.registers[0x08a15c / 4] = 0x40000000 | 1u << sor;
            unsigned slot = sor * 0x30 + head * 4;
            mock.registers[(0x10ec10 + slot) / 4] = 0x40;
            assert(enableGm206Audio(&io, head, sor, &mode, &audio));
            assert(audio.present && audio.enabled && mock.eld_writes == 96);
            assert(!memcmp(mock.eld, audio.eld, 96));
            assert(mock.registers[(0x10ec10 + slot) / 4] == 0x80000043);
            assert(mock.registers[(0x616798 + head * 0x800) / 4] == 0x40060038);
            assert(mock.registers[(0x616548 + head * 0x800) / 4] == head << 4);
            assert(!enableGm206Audio(&io, head, sor, &mode, &audio));
            assert(disableGm206Audio(&io, head, sor, &audio));
            assert(!audio.enabled && !audio.present);
            assert(mock.registers[(0x10ec10 + slot) / 4] == 0x80000040);
            assert(!(mock.registers[(0x616798 + head * 0x800) / 4] & 0x40000000));
            unsigned writes = mock.writes;
            assert(disableGm206Audio(&io, head, sor, &audio) && writes == mock.writes);
        }
    }
    memset(&mock, 0, sizeof(mock));
    mock.registers[0x101034 / 4] = 1;
    assert(enableGm206Audio(&io, 0, 0, &mode, &audio) && audio.present);
    assert(disableGm206Audio(&io, 0, 0, &audio));
    mock.fail = 0x616548;
    assert(!enableGm206Audio(&io, 0, 0, &mode, &audio));
    assert(!audio.present && !audio.enabled);
    mock.fail = 0;
    mode.htotal = 1950;
    unsigned writes = mock.writes;
    assert(enableGm206Audio(&io, 0, 0, &mode, &audio) && mock.writes == writes);
    assert(!audio.enabled && !audio.present);

    if (argc == 2) {
        FILE* file = fopen(argv[1], "rb");
        assert(file && fread(edid, 1, sizeof(edid), file) == sizeof(edid));
        fclose(file);
        assert(readGm206AudioEdid(edid, sizeof(edid), &audio));
        assert(audio.hdmi && audio.audio);
        unsigned name = audio.eld[4] & 31;
        assert((audio.eld[5] >> 4) == 1 && !memcmp(audio.eld + 20 + name, "\x09\x0f\x03", 3));
        printf("Monitor ELD: %u bytes, name=%.*s, stereo LPCM rates=%02x bits=%02x\n",
            audio.eld_size, name, audio.eld + 20, audio.eld[21 + name], audio.eld[22 + name]);
    }
    puts("GM206 ELD parser and HDMI/HDA sequencing tests passed");
    return 0;
}
