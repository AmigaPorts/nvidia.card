/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

struct Gm206FirmwareRange {
    uint32_t offset;
    uint32_t size;
};

struct Gm206FirmwareSegment {
    uint32_t offset;
    uint32_t address;
    uint32_t size;
};

struct Gm206PmuApplication {
    uint32_t entry;
    uint32_t args;
    struct Gm206FirmwareSegment boot;
    struct Gm206FirmwareSegment code;
    struct Gm206FirmwareSegment data;
};

struct Gm206Firmware {
    struct Gm206PmuApplication devinit;
    struct Gm206PmuApplication preos;
    bool has_preos;
    struct Gm206FirmwareRange tables;
    struct Gm206FirmwareRange scripts;
};

// Offsets refer to the raw PCI ROM image. Addresses, entry and args refer to the PMU.
bool readGm206Firmware(const uint8_t* image, unsigned size, struct Gm206Firmware* firmware);

// The display-script directory lives in the legacy image and can be read
// independently of the PMU firmware in the later PCI ROM images.
struct Gm206DisplayDirectory {
    unsigned table, legacy_size, conditions, pll_table, dp_table;
};

bool readGm206DisplayDirectory(const uint8_t* image, unsigned size, struct Gm206DisplayDirectory* directory);

// Optional BIT P v2 graphics controls, followed by one common array of values.
struct Gm206GrConfig {
    uint32_t offset;
    uint8_t controls, values;
};

bool readGm206GrConfig(const uint8_t* image, unsigned size, struct Gm206GrConfig* config);

struct Gm206PerformanceLimits {
    uint32_t settings_script; // Offset in the raw PCI ROM, or zero when absent.
    uint16_t rated_gpc_limit; // The board's GPC limit field in the rated entry.
    uint8_t rated_pstate; // Raw VBIOS ID. P0 is encoded as 0x0f.
    uint16_t boost_gpc_limit; // GPC2 MHz, or zero if unspecified.
    uint16_t voltage_request; // P-state table minimum request word, when present.
    uint16_t rated_memory_mhz; // MCLK in the rated performance row, if present.
};

bool readGm206PerformanceLimits(const uint8_t* image, unsigned size, struct Gm206PerformanceLimits* limits);

// A calibrated VMAP entry before voltage-device rounding. A zero maximum
// indicates that the firmware supplied no usable curve for this clock.
struct Gm206VoltageCurve {
    uint32_t minimum_uv, maximum_uv;
    int32_t constant, linear, quadratic;
};

// Keep only the VMAP entries needed by each request. A chain may
// contain five terms. GM206 also has nested pairs of alternative chains.
#define GM206_MAX_VOLTAGE_TERMS 16
struct Gm206VoltageTerm {
    int32_t minimum_uv, maximum_uv;
    int32_t coefficient[6];
    uint8_t mode, next, left, right;
};

struct Gm206VoltageRequest {
    struct Gm206VoltageTerm terms[GM206_MAX_VOLTAGE_TERMS];
    uint8_t count;
};

struct Gm206VoltageMap {
    struct Gm206VoltageRequest state, limits[3];
    struct Gm206VoltageCurve rated, boost;
    uint8_t version;
};

bool readGm206VoltageMap(const uint8_t* image, unsigned size, const struct Gm206PerformanceLimits* limits,
    struct Gm206VoltageMap* result);

// VBIOS 5.0 linear GPIO voltage selection. Pin numbers are indexed by VID bit.
struct Gm206VoltageTable {
    uint32_t minimum_uv, maximum_uv, base_uv;
    int16_t step_uv;
    uint8_t mask, inverted;
    uint8_t pins[8];
};

bool readGm206VoltageTable(const uint8_t* image, unsigned size, struct Gm206VoltageTable* result);
