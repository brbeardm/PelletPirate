#ifndef COMBUSTION_H
#define COMBUSTION_H

#include <stddef.h>

// Combustion Inc wireless probe receiver — rung 1 (bench scan rehearsal).
//
// NimBLE passive observer that parses Combustion's manufacturer-specific
// advertisements (vendor ID 0x09C7): direct probe ads AND MeatNet-repeated
// ads from the WiFi Display, keyed by probe serial. This rung only observes:
// it logs parsed temps + heap/coex stats to the console every 5 s and serves
// a raw registry dump at GET /api/combustion. It does NOT feed grill_state
// yet — that's rung 2 (see zzz_documentation/
// combustion_wireless_probe_feature_spec.md).
//
// S3-only (same policy as Pushover): BLE stack RAM does not fit the V2
// WROOM-32E budget. On builds without NimBLE every call is a no-op and the
// JSON reports {"enabled":false}.

void combustion_init(void);

// Write the discovered-probe registry as JSON into buf (for /api/combustion).
// Returns bytes written (snprintf semantics, always NUL-terminated).
int combustion_status_json(char *buf, size_t len);

#endif
