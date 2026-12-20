/* SPDX-License-Identifier: MIT */
/* Copyright 2012, 2013, 2014 Red Hat Inc. See COPYING.MIT.
 * BIT tokens, PMU descriptors and GM200 DEVINIT inputs follow Nouveau
 * nvkm/subdev/bios/{bit,base,pmu}.c and devinit/gm200.c at fe6ff8d5d675.
 * Falcon v1 format verified against NVIDIA nvgpu bios.h at 21d928824dc7. */
#include "gm206_firmware.h"
#include "gm206_rom.h"

struct RomLayout {
    const uint8_t* image;
    unsigned legacy_size;
    unsigned data_offset;
    unsigned data_size;
};

static unsigned read16(const uint8_t* p)
{
    return p[0] | (unsigned)p[1] << 8;
}

static uint32_t read32(const uint8_t* p)
{
    return read16(p) | (uint32_t)read16(p + 2) << 16;
}

// VBIOS table pointers count the legacy image followed by the NVIDIA data image.
// An intervening EFI option ROM is visible to PCI but occupies no VBIOS table addresses.
static bool romLayout(const uint8_t* image, unsigned size, struct RomLayout* layout)
{
    unsigned offset = 0;
    for (;;) {
        struct Gm206RomPart part;
        if (inspectGm206RomPart(image + offset, size - offset, &part) != GM206_ROM_OK ||
            !part.size || part.size > size - offset) {
            return false;
        }

        if (offset == 0) {
            if (part.type != 0) {
                return false;
            }
            layout->image = image;
            layout->legacy_size = part.size;
        } else if (part.type == 0xe0 && !layout->data_size) {
            layout->data_offset = offset;
            layout->data_size = part.size;
        }
        if (part.last) {
            return true;
        }
        offset += part.size;
    }
}

static bool resolve(const struct RomLayout* layout, uint32_t pointer, uint32_t size, uint32_t* offset)
{
    if (pointer < layout->legacy_size) {
        if (size > layout->legacy_size - pointer) {
            return false;
        }
        *offset = pointer;
    } else {
        pointer -= layout->legacy_size;
        if (!layout->data_size || pointer > layout->data_size || size > layout->data_size - pointer) {
            return false;
        }
        *offset = layout->data_offset + pointer;
    }
    return true;
}

static const uint8_t* bitHeader(const struct RomLayout* layout)
{
    for (unsigned pos = 0; layout->legacy_size - pos >= 12; ++pos) {
        const uint8_t* header = layout->image + pos;
        if (read16(header) != 0xb8ff || read32(header + 2) != 0x00544942 || read16(header + 6) != 0x0100) {
            continue;
        }

        unsigned length = header[8];
        if (length < 12 || header[9] < 6 || length + (unsigned)header[9] * header[10] > layout->legacy_size - pos) {
            continue;
        }
        uint8_t sum = 0;
        for (unsigned i = 0; i < length; ++i) {
            sum += header[i];
        }
        if (!sum) {
            return header;
        }
    }
    return 0;
}

static const uint8_t* bitData(const struct RomLayout* layout, const uint8_t* bit, unsigned id,
    unsigned version, unsigned required)
{
    const uint8_t* data = 0;
    for (unsigned i = 0; i < bit[10]; ++i) {
        const uint8_t* token = bit + bit[8] + i * bit[9];
        if (token[0] != id) {
            continue;
        }
        unsigned length = read16(token + 2);
        unsigned pointer = read16(token + 4);
        uint32_t offset;
        if (data || token[1] != version || length < required || !pointer ||
            !resolve(layout, pointer, length, &offset)) {
            return 0;
        }
        data = layout->image + offset;
    }
    return data;
}

static bool initRange(const struct RomLayout* layout, const uint8_t* entry, struct Gm206FirmwareRange* range)
{
    unsigned pointer = read16(entry);
    range->size = read16(entry + 2);
    return (!range->size || pointer) && resolve(layout, pointer, range->size, &range->offset);
}

// Nouveau bios/P0260.c, version 0x10. The optional table may be in the
// legacy image or the separate data image following the EFI ROM.
bool readGm206GrConfig(const uint8_t* image, unsigned size, struct Gm206GrConfig* config)
{
    struct RomLayout layout = {0};
    if (!image || !config || !romLayout(image, size, &layout)) {
        return false;
    }

    const uint8_t* bit = bitHeader(&layout);
    if (!bit) {
        return false;
    }
    const uint8_t* power = bitData(&layout, bit, 'P', 2, 0x64);
    uint32_t pointer = power ? read32(power + 0x60) : 0;
    if (!pointer) {
        *config = (struct Gm206GrConfig){0};
        return true;
    }

    uint32_t offset;
    if (!resolve(&layout, pointer, 4, &offset)) {
        return false;
    }
    const uint8_t* table = image + offset;
    unsigned bytes = table[1] + 4u * (table[2] + table[3]);
    if (table[0] != 0x10 || table[1] < 4 || !resolve(&layout, pointer, bytes, &offset)) {
        return false;
    }
    *config = (struct Gm206GrConfig){offset + table[1], table[2], table[3]};
    return true;
}

// Maxwell clock table layout per nvdriver's nvml_ctrl.rs at 16895dc2c3cf
// (MIT, see COPYING.MIT). The virtual table names the performance row by ID.
// Only the physical performance table supplies that row's memory frequency.
static unsigned ratedMemoryMHz(const struct RomLayout* layout, uint32_t pointer,
    struct Gm206PerformanceLimits* limits)
{
    uint32_t offset;
    if (!pointer || !resolve(layout, pointer, 10, &offset)) {
        return 0;
    }

    const uint8_t* table = layout->image + offset;
    unsigned header = table[1], base = table[2], domain = table[3];
    unsigned domains = table[4], entries = table[5];
    unsigned stride = base + domain * domains;
    const unsigned memory = 3;

    if (table[0] != 0x40 || header < 10 || !base || domain < 2 || domains <= memory ||
        !(read16(table + 8) & (1u << memory)) || !resolve(layout, pointer, header + entries * stride, &offset)) {
        return 0;
    }

    unsigned mhz = 0;
    unsigned request = 0;
    for (unsigned i = 0; i < entries; ++i) {
        const uint8_t* row = table + header + stride * i;
        if (row[0] != limits->rated_pstate) {
            continue;
        }

        unsigned clock = read16(row + base + domain * memory);
        if (mhz || (clock >> 14) == 3 || !(clock & 0x3fff)) {
            return 0;
        }
        mhz = clock & 0x3fff;

        // Type 2 uses the low byte as a VMAP index. Preserve the word
        // so other request types and flags cannot be mistaken for it.
        // nvdriver pstate40_table.rs (COPYING.MIT) and GM206 header 0x23.
        if ((header == 0x21 || header == 0x23) && base >= 4 && (table[6] & 0x70) != 0x20) {
            request = read16(row + 2);
        }
    }

    limits->voltage_request = request;
    return mhz;
}

// BIT V v1 on GM206. Accept only the known fuse fields. A ROM must never
// be able to redirect a calibration read to an arbitrary BAR register.
static bool calibrationFields(const struct RomLayout* layout, const uint8_t* bit)
{
    const uint8_t* token = bitData(layout, bit, 'V', 1, 6);
    if (!token || read16(token + 4)) {
        return false;
    }

    unsigned fields = read16(token);
    unsigned registers = read16(token + 2);
    uint32_t offset;
    if (!fields || !registers || !resolve(layout, fields, 3, &offset)) {
        return false;
    }
    const uint8_t* f = layout->image + offset;
    if (!resolve(layout, registers, 3, &offset)) {
        return false;
    }
    const uint8_t* r = layout->image + offset;
    if (f[0] != 0x10 || f[1] != 3 || r[0] != 0x10 || r[1] != 13 ||
        !resolve(layout, fields, 3 + f[1] * f[2], &offset) ||
        !resolve(layout, registers, 3 + r[1] * r[2], &offset)) {
        return false;
    }

    unsigned found = 0;
    for (unsigned i = 0; i < f[2]; ++i) {
        const uint8_t* field = f + 3 + i * f[1];
        if (field[0] != 7 && field[0] != 8) {
            continue;
        }

        unsigned mask = field[0] == 7 ? 1 : 2;
        unsigned last = field[0] == 7 ? 11 : 2;
        unsigned bits = read16(field + 1);
        unsigned index = bits >> 10;
        if ((found & mask) || index >= r[2] || (bits & 0x3ff) != (last << 5)) {
            return false;
        }
        const uint8_t* reg = r + 3 + index * r[1];
        if (reg[0] != 0x34 || read32(reg + 1) != (field[0] == 7 ? 0x0214a8u : 0x0214a0u) ||
            read32(reg + 5) || read32(reg + 9)) {
            return false;
        }
        found |= mask;
    }
    return found == 3;
}

// BIT P VMAP 2.0 limits are signed 22-bit microvolt fields.
// See nvdriver vbios_voltage_map.rs at e4159100d714 (MIT, COPYING.MIT).
static uint32_t voltageField(const uint8_t* value)
{
    return read32(value) & 0x3fffff;
}

static int32_t signedVoltageField(const uint8_t* value)
{
    return (int32_t)(voltageField(value) ^ 0x200000) - 0x200000;
}

// Expand the request while the ROM is available. Children follow their
// parent, so evaluating backwards needs no recursion or firmware pointers.
// Cycles and oversized trees exhaust the bound and invalidate only this
// request. No partial tree is used.
static unsigned voltageTerms(const uint8_t* map, uint8_t root, struct Gm206VoltageTerm* terms)
{
    uint8_t index[GM206_MAX_VOLTAGE_TERMS] = {root};
    uint8_t length[GM206_MAX_VOLTAGE_TERMS] = {1};
    unsigned count = 1;
    for (unsigned i = 0; i < count; ++i) {
        if (index[i] >= map[3]) {
            return 0;
        }

        const uint8_t* row = map + map[1] + map[2] * index[i];
        struct Gm206VoltageTerm* term = &terms[i];
        term->mode = row[0] & 0x1f;
        term->minimum_uv = signedVoltageField(row + 2);
        term->maximum_uv = signedVoltageField(row + 6);
        if (term->minimum_uv > term->maximum_uv) {
            return 0;
        }

        term->next = 0;
        if (row[1] != 0xff) {
            if (count == GM206_MAX_VOLTAGE_TERMS || length[i] >= 5) {
                return 0;
            }
            term->next = count;
            index[count] = row[1];
            length[count++] = length[i] + 1;
        }

        if (term->mode == 3) {
            if (count + 2 > GM206_MAX_VOLTAGE_TERMS) {
                return 0;
            }
            term->left = count;
            term->right = count + 1;
            index[count] = row[10];
            index[count + 1] = row[11];
            length[count] = length[count + 1] = 1;
            count += 2;
        } else if (term->mode <= 1) {
            for (unsigned j = 0; j < 6; ++j) {
                term->coefficient[j] = (int32_t)read32(row + 10 + j * 4);
            }
        } else {
            return 0;
        }
    }
    return count;
}

// Clock-step and voltage-map layout from Nouveau bios/{cstep,vmap}.c
// (MIT, see COPYING.MIT). Require an exact, unambiguous GPC2 frequency.
static struct Gm206VoltageCurve voltageCurve(const uint8_t* steps, unsigned count,
    const uint8_t* map, unsigned mhz)
{
    const struct Gm206VoltageCurve unavailable = {0};
    unsigned index = 0xff;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t* step = steps + 5 * i;
        if (read16(step) == mhz) {
            if (index != 0xff || step[4] >= map[3]) {
                return unavailable;
            }
            index = step[4];
        }
    }

    if (!mhz || index >= map[3]) {
        return unavailable;
    }
    const uint8_t* row = map + map[1] + map[2] * index;
    struct Gm206VoltageCurve curve = {
        .minimum_uv = voltageField(row + 2), .maximum_uv = voltageField(row + 6),
        .constant = (int32_t)read32(row + 10), .linear = (int32_t)read32(row + 14),
        .quadratic = (int32_t)read32(row + 18)
    };
    if ((row[0] & 0x1f) != 0 || !curve.minimum_uv || curve.maximum_uv < curve.minimum_uv ||
        (curve.maximum_uv & 0x200000)) {
        return unavailable;
    }

    // Only report a speedo-only curve if every linked adjustment clamps
    // to zero. A temperature-dependent entry needs a valid thermal sample.
    for (unsigned length = 1; row[1] != 0xff; ++length) {
        if (length >= 5 || row[1] >= map[3]) {
            return unavailable;
        }
        row = map + map[1] + map[2] * row[1];
        if ((row[0] & 0x1f) > 1 || voltageField(row + 2) || voltageField(row + 6)) {
            return unavailable;
        }
    }
    return curve;
}

bool readGm206VoltageMap(const uint8_t* image, unsigned size, const struct Gm206PerformanceLimits* limits,
    struct Gm206VoltageMap* result)
{
    struct RomLayout layout = {0};
    if (!image || !limits || !result || !romLayout(image, size, &layout)) {
        return false;
    }

    const uint8_t* bit = bitHeader(&layout);
    const uint8_t* power = bit ? bitData(&layout, bit, 'P', 2, 0x38) : 0;
    if (!power || !calibrationFields(&layout, bit)) {
        return false;
    }

    uint32_t offset;
    uint32_t pointer = read32(power + 0x20);
    if (!pointer || !resolve(&layout, pointer, 12, &offset)) {
        return false;
    }
    const uint8_t* map = image + offset;
    if (map[0] != 0x20 || (map[1] != 12 && map[1] != 13 && map[1] != 15) ||
        map[2] != 34 || read16(map + 10) ||
        !resolve(&layout, pointer, map[1] + map[2] * map[3], &offset)) {
        return false;
    }

    pointer = read32(power + 0x34);
    if (!pointer || !resolve(&layout, pointer, 6, &offset)) {
        return false;
    }
    const uint8_t* table = image + offset;
    unsigned start = table[1] + table[2] * table[3];
    if (table[0] != 0x10 || table[1] < 6 || table[2] < 4 || table[4] != 5 ||
        !resolve(&layout, pointer, start + table[4] * table[5], &offset)) {
        return false;
    }

    unsigned count = 0;
    for (unsigned i = 0; i < table[3]; ++i) {
        const uint8_t* row = table + table[1] + i * table[2];
        if (((read16(row) >> 5) & 15) == limits->rated_pstate) {
            if (count || row[3] >= table[5]) {
                return false;
            }
            count = row[3] + 1;
        }
    }

    struct Gm206VoltageCurve rated = voltageCurve(table + start, count, map, limits->rated_gpc_limit);
    struct Gm206VoltageCurve boost = voltageCurve(table + start, count, map, limits->boost_gpc_limit);
    if (!rated.maximum_uv && !boost.maximum_uv) {
        return false;
    }

    result->version = map[4] & 7;
    result->rated = rated;
    result->boost = boost;
    result->state.count = (limits->voltage_request & 0xff00) == 0x0800 ?
        voltageTerms(map, limits->voltage_request & 0xff, result->state.terms) : 0;

    // VMAP 2.0 header entries (nvdriver, reports/vbios-voltage-map-rea).
    // Only report a ceiling when all three limit chains are available.
    static const uint8_t fields[] = {7, 12, 8};
    for (unsigned i = 0; i < sizeof(fields); ++i) {
        struct Gm206VoltageRequest* request = &result->limits[i];
        request->count = map[1] > fields[i] ? voltageTerms(map, map[fields[i]], request->terms) : 0;
    }
    return true;
}

// NVIDIA Virtual P-state Table Specification, version 1.0.
bool readGm206PerformanceLimits(const uint8_t* image, unsigned size, struct Gm206PerformanceLimits* limits)
{
    struct RomLayout layout = {0};
    if (!image || !limits || !romLayout(image, size, &layout)) {
        return false;
    }

    const uint8_t* bit = bitHeader(&layout);
    const uint8_t* power = bit ? bitData(&layout, bit, 'P', 2, 0x3c) : 0;
    if (!power) {
        return false;
    }

    uint32_t pointer = read32(power + 0x38);
    uint32_t offset;
    if (!pointer || !resolve(&layout, pointer, 18, &offset)) {
        return false;
    }

    const uint8_t* table = image + offset;
    unsigned header = table[1], entry = table[2], domain = table[3];
    unsigned domains = table[4], entries = table[5], rated = table[17];
    unsigned stride = entry + domain * domains;
    if (table[0] != 0x10 || header < 20 || entry < 5 || domain < 2 || !domains || rated >= entries ||
        !resolve(&layout, pointer, header + stride * entries, &offset)) {
        return false;
    }

    const uint8_t* rated_entry = table + header + rated * stride;
    if (rated_entry[0] == 0xff) {
        return false;
    }

    // The specification identifies the sole populated domain as GPC.
    uint16_t gpc = 0;
    for (unsigned i = 0; i < domains; ++i) {
        unsigned value = read16(rated_entry + entry + i * domain);
        if (value) {
            if (gpc) {
                return false;
            }
            gpc = value;
        }
    }

    struct Gm206PerformanceLimits result = {.rated_gpc_limit = gpc, .rated_pstate = rated_entry[0]};
    uint32_t script = read32(power + 0x1c);
    if (!gpc || (script && !resolve(&layout, script, 1, &result.settings_script))) {
        return false;
    }

    // Separate optional fields. An absent boost row or unsupported memory
    // table must leave the independently validated base clock available.
    unsigned boost = table[16];
    if ((header == 23 || header == 24) && entry == 5 && domain == 2 && domains == 1 && boost < entries) {
        const uint8_t* row = table + header + boost * stride;
        unsigned limit = read16(row + entry) & 0x3fff;
        if (row[0] == result.rated_pstate && limit >= gpc) {
            result.boost_gpc_limit = limit;
        }
    }

    result.rated_memory_mhz = ratedMemoryMHz(&layout, read32(power), &result);
    *limits = result;
    return true;
}

bool readGm206DisplayDirectory(const uint8_t* image, unsigned size, struct Gm206DisplayDirectory* directory)
{
    struct Gm206RomPart part;
    if (!directory || inspectGm206RomPart(image, size, &part) != GM206_ROM_OK ||
        part.type != 0 || part.size > size) {
        return false;
    }

    struct RomLayout layout = {.image = image, .legacy_size = part.size};
    const uint8_t* bit = bitHeader(&layout);
    const uint8_t* entry = bit ? bitData(&layout, bit, 'U', 1, 2) : 0;
    if (!entry) {
        return false;
    }

    unsigned offset = read16(entry);
    if (!offset || offset > part.size - 5) {
        return false;
    }
    entry = bitData(&layout, bit, 'I', 1, 8);
    unsigned conditions = entry ? read16(entry + 6) : 0;
    if (conditions > part.size - 12) {
        return false;
    }
    entry = bitData(&layout, bit, 'C', 1, 10);
    uint32_t pll = entry ? read16(entry + 8) : 0;
    if (!entry) {
        entry = bitData(&layout, bit, 'C', 2, 4);
        pll = entry ? read32(entry) : 0;
    }
    entry = bitData(&layout, bit, 'd', 1, 2);
    unsigned dp = entry ? read16(entry) : 0;
    *directory = (struct Gm206DisplayDirectory){.table = offset, .legacy_size = part.size,
        .conditions = conditions, .pll_table = pll, .dp_table = dp};
    return true;
}

static bool application(const struct RomLayout* layout, uint32_t pointer, struct Gm206PmuApplication* app)
{
    uint32_t offset;
    if (!pointer || !resolve(layout, pointer, 0x30, &offset)) {
        return false;
    }

    const uint8_t* desc = layout->image + offset;
    uint32_t stored_size = read32(desc);
    uint32_t base = read32(desc + 0x10);
    uint32_t imem_size = read32(desc + 0x14);
    uint32_t start = read32(desc + 0x18);
    uint32_t end = read32(desc + 0x1c);
    uint32_t code_size = read32(desc + 0x20);
    uint32_t data_offset = read32(desc + 0x24);
    uint32_t data_address = read32(desc + 0x28);
    uint32_t data_size = read32(desc + 0x2c);

    // A set low bit identifies a later, versioned descriptor. GM206 uses an uncompressed v1 image.
    if ((stored_size & 1) || stored_size != read32(desc + 4) || stored_size > UINT32_MAX - 0x30 ||
        !resolve(layout, pointer, 0x30 + stored_size, &offset) ||
        end < start || end > UINT32_MAX - base || code_size > UINT32_MAX - (base + end) ||
        data_size > UINT32_MAX - data_address || data_offset > stored_size || data_size > stored_size - data_offset) {
        return false;
    }
    uint32_t boot_size = end - start;
    if ((!boot_size && !code_size) || imem_size > stored_size || boot_size > imem_size ||
        code_size > imem_size - boot_size) {
        return false;
    }

    uint32_t payload = offset + 0x30;
    app->entry = read32(desc + 8);
    app->args = read32(desc + 12);
    app->boot = (struct Gm206FirmwareSegment){payload, base + start, boot_size};
    app->code = (struct Gm206FirmwareSegment){payload + boot_size, base + end, code_size};
    app->data = (struct Gm206FirmwareSegment){payload + data_offset, data_address, data_size};
    return true;
}

bool readGm206Firmware(const uint8_t* image, unsigned size, struct Gm206Firmware* firmware)
{
    struct RomLayout layout = {0};
    if (!image || !firmware || !romLayout(image, size, &layout)) {
        return false;
    }
    const uint8_t* bit = bitHeader(&layout);
    if (!bit) {
        return false;
    }
    const uint8_t* falcon = bitData(&layout, bit, 'p', 2, 4);
    const uint8_t* init = bitData(&layout, bit, 'I', 1, 0x1c);
    struct Gm206Firmware result = {0};
    if (!falcon || !init || !initRange(&layout, init + 0x14, &result.tables) ||
        !initRange(&layout, init + 0x18, &result.scripts)) {
        return false;
    }

    uint32_t pointer = read32(falcon);
    uint32_t offset;
    if (!pointer || !resolve(&layout, pointer, 6, &offset)) {
        return false;
    }
    const uint8_t* table = image + offset;
    if (table[0] != 1 || table[1] < 6 || table[2] < 6 || table[4] != 1 || table[5] != 0x30 ||
        !resolve(&layout, pointer, table[1] + (unsigned)table[2] * table[3], &offset)) {
        return false;
    }

    bool has_devinit = false;
    for (unsigned i = 0; i < table[3]; ++i) {
        const uint8_t* record = table + table[1] + i * table[2];
        if (record[1] != 1) { // PMU
            continue;
        }
        if (record[0] == 4) {
            if (has_devinit || !application(&layout, read32(record + 2), &result.devinit)) {
                return false;
            }
            has_devinit = true;
        } else if (record[0] == 1) {
            if (result.has_preos || !application(&layout, read32(record + 2), &result.preos)) {
                return false;
            }
            result.has_preos = true;
        }
    }
    if (!has_devinit) {
        return false;
    }
    *firmware = result;
    return true;
}

// Voltage table fields per Nouveau nvkm/subdev/bios/volt.c (Copyright 2012
// Nouveau Community, MIT, see COPYING.MIT). Pin assignments follow NVIDIA DCB 4.1.
bool readGm206VoltageTable(const uint8_t* image, unsigned size, struct Gm206VoltageTable* result)
{
    struct RomLayout layout = {0};
    if (!image || !result || !romLayout(image, size, &layout)) {
        return false;
    }

    const uint8_t* bit = bitHeader(&layout);
    const uint8_t* power = bit ? bitData(&layout, bit, 'P', 2, 16) : 0;
    uint32_t pointer = power ? read32(power + 12) : 0;
    uint32_t offset;
    if (!pointer || !resolve(&layout, pointer, 24, &offset)) {
        return false;
    }

    const uint8_t* table = image + offset;
    if (table[0] != 0x50 || table[1] < 24 || (table[4] & 3) != 2 || !table[6] ||
        !resolve(&layout, pointer, table[1] + table[2] * table[3], &offset)) {
        return false;
    }

    struct Gm206VoltageTable v = {
        .minimum_uv = read32(table + 10),
        .maximum_uv = read32(table + 14),
        .base_uv = read32(table + 18) & 0x00ffffff,
        .step_uv = (int16_t)read16(table + 22),
        .mask = table[6]
    };
    if (!v.minimum_uv || v.minimum_uv > v.maximum_uv || !v.base_uv || !v.step_uv) {
        return false;
    }

    const uint8_t* gpio = gm206GpioTable(image, layout.legacy_size);
    if (!gpio) {
        return false;
    }

    static const uint8_t vsel[] = {4, 5, 6, 26, 115, 116, 117, 118};
    unsigned found = 0;
    bool assigned[64] = {false};
    for (unsigned i = 0; i < gpio[2]; ++i) {
        const uint8_t* line = gpio + gpio[1] + i * gpio[3];
        unsigned j = 0;
        while (j < sizeof(vsel) && line[1] != vsel[j]) {
            ++j;
        }
        unsigned mask = 1u << j;
        if (!(v.mask & mask)) {
            continue;
        }

        // Require ordinary, complementary outputs. Dedicated lock pins,
        // hardware-driven signals and PWM regulators need different readers.
        unsigned pin = line[0] & 63;
        unsigned drive = line[4] >> 4;
        if ((found & mask) || assigned[pin] || (line[0] & 0x40) || line[2] ||
            (line[3] & 0x80) || (drive != 1 && drive != 4)) {
            return false;
        }

        found |= mask;
        assigned[pin] = true;
        v.pins[j] = pin;
        if (drive == 1) {
            v.inverted |= mask;
        }
    }

    if (found != v.mask) {
        return false;
    }
    *result = v;
    return true;
}
