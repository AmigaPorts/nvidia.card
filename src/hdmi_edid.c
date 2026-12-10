/* SPDX-License-Identifier: MPL-2.0 */
/* ELD field layout: MIT-licensed drm_eld.h, Copyright 2023 Intel Corporation.
 * See COPYING.MIT and SOURCES.md. EDID parsing here is independent. */
#include "gm206_audio.h"

static bool checksum(const uint8_t* block)
{
    unsigned sum = 0;
    for (unsigned i = 0; i < 128; ++i) {
        sum += block[i];
    }
    return !(sum & 255);
}

bool readGm206AudioEdid(const uint8_t* edid, unsigned bytes, struct Gm206Audio* audio)
{
    if (!audio || !edid || bytes < 128 || bytes % 128 || edid[0] || edid[7] ||
        edid[1] != 255 || edid[2] != 255 || edid[3] != 255 || edid[4] != 255 ||
        edid[5] != 255 || edid[6] != 255 || edid[18] != 1 || !(edid[20] & 128) ||
        bytes < (1u + edid[126]) * 128 || !checksum(edid)) {
        return false;
    }

    struct Gm206Audio result = {0};
    unsigned name = 0, count = 0, revision = 0;
    for (unsigned at = 54; at + 18 <= 126; at += 18) {
        if (!edid[at] && !edid[at + 1] && !edid[at + 2] && edid[at + 3] == 0xfc && !edid[at + 4]) {
            for (name = 0; name < 13 && edid[at + 5 + name] != 10; ++name) {
                result.eld[20 + name] = edid[at + 5 + name];
            }
            while (name && result.eld[20 + name - 1] == ' ') {
                --name;
            }
            for (unsigned i = name; i < 13; ++i) {
                result.eld[20 + i] = 0;
            }
            break;
        }
    }

    for (unsigned block = 1; block <= edid[126]; ++block) {
        const uint8_t* cea = edid + block * 128;
        if (!checksum(cea)) {
            return false;
        }
        if (cea[0] != 2) {
            continue;
        }
        if (cea[1] > revision) {
            revision = cea[1];
        }
        result.audio |= !!(cea[3] & 0x40);
        if (!cea[2]) {
            continue;
        }
        if (cea[2] < 4 || cea[2] > 127) {
            return false;
        }

        for (unsigned at = 4; at < cea[2];) {
            unsigned tag = cea[at] >> 5, length = cea[at] & 31;
            const uint8_t* data = cea + at + 1;
            if (at + 1 + length > cea[2]) {
                return false;
            }
            if (tag == 1) {
                if (length % 3) {
                    return false;
                }
                result.audio |= length != 0;
                for (unsigned sad = 0; sad < length / 3 && count < 15; ++sad, ++count) {
                    for (unsigned i = 0; i < 3; ++i) {
                        result.eld[20 + name + count * 3 + i] = data[sad * 3 + i];
                    }
                }
            } else if (tag == 4 && length >= 1) {
                result.eld[7] = data[0] & 0x7f;
            } else if (tag == 3 && length >= 5 && data[0] == 3 && data[1] == 12 && !data[2]) {
                result.hdmi = true;
                if (length >= 6 && (data[5] & 0x80)) {
                    result.eld[5] |= 2; // Supports ACP/ISRC packets.
                }
            }
            at += 1 + length;
        }
    }

    result.eld[0] = 2 << 3; // ELD baseline format for CEA-861D and earlier.
    result.eld[2] = (16 + name + 3 * count + 3) / 4;
    result.eld[4] = (revision > 7 ? 7 : revision) << 5 | name;
    result.eld[5] |= count << 4; // HDMI connection, no HDCP capability claimed.
    for (unsigned i = 0; i < 4; ++i) {
        result.eld[16 + i] = edid[8 + i];
    }
    result.eld_size = 4 + 4 * result.eld[2];
    result.audio &= result.hdmi;
    *audio = result;
    return true;
}
