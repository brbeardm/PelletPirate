#ifndef COMBUSTION_H
#define COMBUSTION_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

// Combustion Inc wireless probe receiver — rung 2 (grill_state integration).
//
// NimBLE passive observer that parses Combustion's manufacturer-specific
// advertisements (vendor ID 0x09C7): direct probe ads AND MeatNet-repeated
// ads from the WiFi Display, keyed by probe serial.
//
// Admission model (spec §3, revised 2026-12-14): scanning never stops —
// the broadcast IS the data link. The gate is roster admission:
//   - A serial is ADMISSIBLE once heard at least once as a DIRECT probe ad
//     (product type 1) or when it's already activated. This is the ghost
//     filter: the WiFi Display's own MeatNet beacon only ever arrives as a
//     repeated/node ad and can never be offered for activation.
//   - combustion_activate() binds a discovered serial to the first free
//     wireless slot (grill_state slots 4-7) and assigns the LOWEST FREE W
//     number — labels are dense over the configured set (first probe added
//     is always W1); Forget releases the label. Persisted in NVS.
//   - Active serials rejoin silently, anytime, including mid-cook.
// The feeder task pushes core/ambient/rssi/battery into grill_state every
// second and runs the 30s staleness engine + JOINED/LOST/BATT cook-log
// events + the wireless-PID-source fallback trigger.
//
// S3-only (same policy as Pushover): BLE stack RAM does not fit the V2
// WROOM-32E budget. On builds without NimBLE every call is a no-op and the
// JSON reports {"enabled":false}.

void combustion_init(void);

// Write the wireless-probe JSON for GET /api/wireless into buf:
// {"enabled":true,"bound":[{slot,wnum,serial,core_f,ambient_f,rssi,
//  batt_low,online,age_s}...],"found":[{serial,core_f,rssi,age_s}...]}
// "found" lists admissible, unbound serials seen in the last 2 minutes.
// Returns bytes written (snprintf semantics, always NUL-terminated).
int combustion_status_json(char *buf, size_t len);

// Activate a discovered probe: bind serial to the first free wireless slot,
// assign the lowest free W number, persist to NVS. Returns the grill_state
// slot (4-7), or -1 (unknown/ghost serial) / -2 (all 4 slots taken).
int combustion_activate(uint32_t serial);

// Forget a bound probe: frees its slot, clears the slot's cook config, and
// releases its W number (the next activation takes the lowest free label).
// The serial reverts to needs-activation-on-next-sight.
bool combustion_forget(uint32_t serial);

// Enumerations for the LCD wireless screen (and anything else native).
typedef struct {
    uint32_t serial;
    int slot;        // grill_state slot 4-7, or -1 for discovered entries
    uint8_t wnum;    // bound: the probe's W number; discovered: the W number
                     // the next activation will assign (lowest free)
    float core_f;
    float ambient_f;
    int rssi;
    bool batt_low;
    bool online;
    int age_s;       // seconds since last ad (-1 = never seen this boot)
} combustion_probe_info_t;

// Fill out[] with bound probes (slot order). Returns count (0-4).
int combustion_get_bound(combustion_probe_info_t *out, int max);
// Fill out[] with admissible, unbound serials heard recently. Returns count.
int combustion_get_discovered(combustion_probe_info_t *out, int max);

#endif
