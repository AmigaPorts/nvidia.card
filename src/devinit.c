/* SPDX-License-Identifier: MPL-2.0 */
/* G84 BIT_NVINIT_PTRS and BIT_MEMORY_PTRS v1, NVIDIA BIOS Information Table specification. */
#include "g84.h"

static unsigned readWord(const uint8_t* ptr)
{
    return ptr[0] | (unsigned)ptr[1] << 8;
}

bool describeG84Init(const uint8_t* image, unsigned size, unsigned strap, struct G84Init* result)
{
    if (!image || !result || strap >= 16 || size < 12 || size > G84_PROM_SIZE) {
        return false;
    }

    for (unsigned pos = 0; pos <= size - 12; ++pos) {
        const uint8_t* header = image + pos;
        if (readWord(header) != 0xb8ff || header[2] != 'B' || header[3] != 'I' || header[4] != 'T' || header[5] ||
            readWord(header + 6) != 0x0100) {
            continue;
        }

        unsigned length = header[8];
        unsigned stride = header[9];
        unsigned count = header[10];
        if (length < 12 || stride < 6 || length + count * stride > size - pos) {
            continue;
        }
        uint8_t checksum = 0;
        for (unsigned i = 0; i < length; ++i) {
            checksum += header[i];
        }
        if (checksum) {
            continue;
        }

        struct G84Init init = {0};
        for (unsigned i = 0; i < count; ++i) {
            const uint8_t* token = header + length + i * stride;
            if (token[0] != 'I' && token[0] != 'M' && token[0] != 'C' && token[0] != 'U') {
                continue;
            }

            unsigned bytes = readWord(token + 2);
            unsigned offset = readWord(token + 4);
            if (!offset) {
                continue;
            }
            if (token[0] == 'U') {
                if (token[1] == 1 && bytes >= 2 && offset < size && bytes <= size - offset) {
                    init.display_table = readWord(image + offset);
                }
                continue;
            }
            if (token[0] == 'C') {
                if (token[1] == 1 && bytes >= 10 && offset < size && bytes <= size - offset) {
                    init.pll_table = readWord(image + offset + 8);
                }
                continue;
            }
            if (token[1] != 1 || offset >= size || bytes > size - offset) {
                return false;
            }

            const uint8_t* data = image + offset;
            if (token[0] == 'M') {
                if (bytes < 5 || init.groups) {
                    return false;
                }
                init.groups = data[2];
                unsigned table = readWord(data + 3);
                if (table && (table > size || size - table < 16)) {
                    return false;
                }
                init.group = table ? image[table + strap] : strap;
                if (init.group >= init.groups) {
                    return false;
                }
            } else {
                if (bytes < 2 || init.script_table) {
                    return false;
                }
                init.script_table = readWord(data);
                if (bytes >= 6) {
                    init.macros = readWord(data + 4);
                }
                if (bytes >= 8) {
                    init.conditions = readWord(data + 6);
                }
                if (bytes >= 16) {
                    init.last_script = readWord(data + 14);
                }
                if (!init.script_table) {
                    return false;
                }
                for (unsigned entry = init.script_table;; entry += 2) {
                    if (entry > size - 2) {
                        return false;
                    }
                    unsigned script = readWord(image + entry);
                    if (!script) {
                        break;
                    }
                    if (script >= size) {
                        return false;
                    }
                    ++init.scripts;
                }
            }
        }
        if (!init.scripts || !init.groups) {
            return false;
        }

        *result = init;
        return true;
    }
    return false;
}
