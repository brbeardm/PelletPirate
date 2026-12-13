// Combustion Inc wireless probe receiver — rung 1 bench scan (observer only).
//
// Protocol re-verified 2026-12-12 against the official spec repo
// (combustion-inc/combustion-documentation, probe_ble_specification.rst +
// meatnet_node_ble_specification.rst):
//
//   Manufacturer-specific AD, company ID 0x09C7, then:
//     [0]      product type (1 = probe direct, 2 = MeatNet repeater node,
//              3..6 = Display/Booster/Gauge/Engine; != 1 carries REPEATED
//              probe data — serial below is the PROBE's, not the node's)
//     [1..4]   probe serial number (4 bytes)
//     [5..17]  8 thermistor temps, 13 bits each, LSB-first bitstream;
//              °C = raw * 0.05 - 20
//     [18]     mode/ID: bits0-1 mode (0 Normal, 1 InstantRead, 3 Error),
//              bits2-4 color ID, bits5-7 probe number 0-7
//     [19]     bit0 battery (1 = low); virtual sensors: bits1-3 core
//              (T1..T6), bits4-5 surface (T4..T7), bits6-7 ambient (T5..T8)
//     [20]     network info: repeated ads carry hop count in bits0-1 (+1);
//              unused (0) in direct probe ads
//     [21]     overheating sensor flags (bitmask T1..T8)
//
// Probes advertise every 250 ms; scan is passive and duty-cycled (50 ms
// window / 300 ms interval ≈ 17%) so WiFi keeps the radio most of the time —
// effective update lands at ~1-2 s per probe, comparable to the 2 s RTD loop.
//
// Rung-1 acceptance instrumentation: internal-heap free logged before/after
// BLE init and in every 5 s status line, alongside per-probe direct/repeated
// ad rates. Soak = hours of this + live web UI with zero WiFi drops.

#include "combustion.h"
#include "sdkconfig.h"
#include "esp_log.h"
#include <stdio.h>

static const char *TAG = "combustion";

#if CONFIG_BT_NIMBLE_ENABLED

#include <string.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/ble_gap.h"

#define COMB_VENDOR_ID      0x09C7
#define COMB_PAYLOAD_MIN    22        // through battery/virtual byte
#define COMB_PTYPE_PROBE    1

#define MAX_TRACKED         8         // registry slots (fleet grows to 4)
#define LOG_PERIOD_MS       5000

// Passive scan duty cycle, units of 0.625 ms
#define SCAN_ITVL           480       // 300 ms
#define SCAN_WINDOW         80        // 50 ms

typedef struct {
    uint32_t serial;                  // little-endian u32 of payload[1..4]
    uint8_t  raw_serial[4];           // as-received byte order (bench check)
    int64_t  last_seen_us;
    uint32_t n_direct, n_repeat;      // lifetime ad counts
    int8_t   rssi;                    // last ad, either path
    uint8_t  ptype;                   // product type of last ad
    uint8_t  hop;                     // last repeated-ad hop count (1-4)
    uint8_t  mode, color, probe_num;
    uint8_t  batt_low;
    uint8_t  vcore, vsurf, vamb;      // resolved sensor indices 0-7
    uint8_t  overheat;
    float    temps_c[8];
} comb_probe_t;

static comb_probe_t s_reg[MAX_TRACKED];
static int s_reg_count;
static SemaphoreHandle_t s_lock;
static uint32_t s_ads_dropped;        // 0x09C7 ads rejected (short/garbled)

static const char *mode_name(uint8_t m)
{
    switch (m) {
    case 0:  return "Normal";
    case 1:  return "Instant";
    case 3:  return "Error";
    default: return "Rsvd";
    }
}

// Extract 13-bit sensor idx (0-7) from the LSB-first packed 13-byte field
static uint16_t temp13(const uint8_t *d, int idx)
{
    int bit = idx * 13;
    int byte = bit >> 3, sh = bit & 7;
    uint32_t v = d[byte] | ((uint32_t)d[byte + 1] << 8);
    if (byte + 2 < 13) v |= (uint32_t)d[byte + 2] << 16;
    return (v >> sh) & 0x1FFF;
}

static inline float c_to_f(float c) { return c * 1.8f + 32.0f; }

static void parse_ad(const uint8_t *p, uint8_t len, int8_t rssi)
{
    // p points past the 2-byte company ID; len is the remaining payload
    if (len < COMB_PAYLOAD_MIN) {
        s_ads_dropped++;
        return;
    }
    uint32_t serial = (uint32_t)p[1] | ((uint32_t)p[2] << 8) |
                      ((uint32_t)p[3] << 16) | ((uint32_t)p[4] << 24);
    if (serial == 0 || serial == 0xFFFFFFFF) return;  // node idle beacon

    xSemaphoreTake(s_lock, portMAX_DELAY);
    comb_probe_t *e = NULL;
    for (int i = 0; i < s_reg_count; i++) {
        if (s_reg[i].serial == serial) { e = &s_reg[i]; break; }
    }
    if (!e) {
        if (s_reg_count >= MAX_TRACKED) {
            xSemaphoreGive(s_lock);
            return;
        }
        e = &s_reg[s_reg_count++];
        memset(e, 0, sizeof(*e));
        e->serial = serial;
        memcpy(e->raw_serial, &p[1], 4);
        ESP_LOGI(TAG, "NEW device: serial %08" PRIX32
                 " (raw bytes %02X %02X %02X %02X) ptype=%u rssi=%d",
                 serial, p[1], p[2], p[3], p[4], p[0], rssi);
    }

    e->last_seen_us = esp_timer_get_time();
    e->rssi = rssi;
    e->ptype = p[0];
    if (p[0] == COMB_PTYPE_PROBE) {
        e->n_direct++;
        e->hop = 0;
    } else {
        e->n_repeat++;
        if (len > 20) e->hop = (p[20] & 0x03) + 1;
    }

    for (int i = 0; i < 8; i++)
        e->temps_c[i] = (float)temp13(&p[5], i) * 0.05f - 20.0f;

    uint8_t mid = p[18], bv = p[19];
    e->mode      = mid & 0x03;
    e->color     = (mid >> 2) & 0x07;
    e->probe_num = ((mid >> 5) & 0x07) + 1;
    e->batt_low  = bv & 0x01;
    e->vcore     = (bv >> 1) & 0x07;         // T1..T6 -> idx 0-5
    e->vsurf     = ((bv >> 4) & 0x03) + 3;   // T4..T7 -> idx 3-6
    e->vamb      = ((bv >> 6) & 0x03) + 4;   // T5..T8 -> idx 4-7
    e->overheat  = (len > 21) ? p[21] : 0;
    xSemaphoreGive(s_lock);
}

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    if (event->type != BLE_GAP_EVENT_DISC) return 0;

    struct ble_hs_adv_fields fields;
    if (ble_hs_adv_parse_fields(&fields, event->disc.data,
                                event->disc.length_data) != 0)
        return 0;
    if (fields.mfg_data == NULL || fields.mfg_data_len < 2) return 0;

    uint16_t vendor = fields.mfg_data[0] | (fields.mfg_data[1] << 8);
    if (vendor != COMB_VENDOR_ID) return 0;

    parse_ad(fields.mfg_data + 2, fields.mfg_data_len - 2,
             event->disc.rssi);
    return 0;
}

static void start_scan(void)
{
    struct ble_gap_disc_params params = {
        .itvl = SCAN_ITVL,
        .window = SCAN_WINDOW,
        .passive = 1,
        .filter_duplicates = 0,   // every ad is a live temp sample
    };
    int rc = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, BLE_HS_FOREVER, &params,
                          gap_event_cb, NULL);
    if (rc != 0)
        ESP_LOGE(TAG, "ble_gap_disc failed: %d", rc);
    else
        ESP_LOGI(TAG, "passive scan up (window %d/%d ms)",
                 SCAN_WINDOW * 625 / 1000, SCAN_ITVL * 625 / 1000);
}

static void on_sync(void)
{
    ESP_LOGI(TAG, "NimBLE synced; internal heap free=%u min=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    start_scan();
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE reset, reason=%d", reason);
}

static void host_task(void *param)
{
    nimble_port_run();                // returns on nimble_port_stop()
    nimble_port_freertos_deinit();
}

// 5 s soak logger: per-probe parse + ad rates + heap. This console stream
// IS the rung-1 bench record — capture it during the multi-hour soak.
static void log_task(void *arg)
{
    uint32_t pv_direct[MAX_TRACKED] = {0}, pv_repeat[MAX_TRACKED] = {0};

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(LOG_PERIOD_MS));
        int64_t now = esp_timer_get_time();

        xSemaphoreTake(s_lock, portMAX_DELAY);
        int n = s_reg_count;
        comb_probe_t snap[MAX_TRACKED];
        memcpy(snap, s_reg, sizeof(snap));
        uint32_t dropped = s_ads_dropped;
        xSemaphoreGive(s_lock);

        for (int i = 0; i < n; i++) {
            comb_probe_t *e = &snap[i];
            float dps = (e->n_direct - pv_direct[i]) * 1000.0f / LOG_PERIOD_MS;
            float rps = (e->n_repeat - pv_repeat[i]) * 1000.0f / LOG_PERIOD_MS;
            pv_direct[i] = e->n_direct;
            pv_repeat[i] = e->n_repeat;
            int age_s = (int)((now - e->last_seen_us) / 1000000);
            ESP_LOGI(TAG,
                "%08" PRIX32 " #%u %s core=%.1fF(T%u) amb=%.1fF(T%u) "
                "surf=%.1fF(T%u) batt=%s rssi=%d ads=%.1f/s+%.1f/s rep "
                "hop=%u age=%ds%s",
                e->serial, e->probe_num, mode_name(e->mode),
                c_to_f(e->temps_c[e->vcore]), e->vcore + 1,
                c_to_f(e->temps_c[e->vamb]), e->vamb + 1,
                c_to_f(e->temps_c[e->vsurf]), e->vsurf + 1,
                e->batt_low ? "LOW" : "OK", e->rssi, dps, rps,
                e->hop, age_s, e->overheat ? " OVERHEAT" : "");
            ESP_LOGD(TAG,
                "%08" PRIX32 " raw C: %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f",
                e->serial, e->temps_c[0], e->temps_c[1], e->temps_c[2],
                e->temps_c[3], e->temps_c[4], e->temps_c[5], e->temps_c[6],
                e->temps_c[7]);
        }
        ESP_LOGI(TAG, "heap internal free=%u min=%u largest=%u dropped=%" PRIu32,
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
            dropped);
    }
}

void combustion_init(void)
{
    s_lock = xSemaphoreCreateMutex();

    ESP_LOGI(TAG, "pre-BLE internal heap free=%u min=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s — wireless probes off",
                 esp_err_to_name(err));
        return;
    }

    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    nimble_port_freertos_init(host_task);

    ESP_LOGI(TAG, "post-BLE internal heap free=%u min=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    xTaskCreate(log_task, "comb_log", 4096, NULL, 3, NULL);
}

int combustion_status_json(char *buf, size_t len)
{
    int64_t now = esp_timer_get_time();
    int off = snprintf(buf, len, "{\"enabled\":true,\"probes\":[");

    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < s_reg_count; i++) {
        comb_probe_t *e = &s_reg[i];
        off += snprintf(buf + off, len > (size_t)off ? len - off : 0,
            "%s{\"serial\":\"%08" PRIX32 "\",\"num\":%u,\"mode\":\"%s\","
            "\"core_f\":%.1f,\"ambient_f\":%.1f,\"surface_f\":%.1f,"
            "\"batt_low\":%u,\"rssi\":%d,\"direct\":%" PRIu32
            ",\"repeated\":%" PRIu32 ",\"hop\":%u,\"age_s\":%d,"
            "\"overheat\":%u}",
            i ? "," : "", e->serial, e->probe_num, mode_name(e->mode),
            c_to_f(e->temps_c[e->vcore]), c_to_f(e->temps_c[e->vamb]),
            c_to_f(e->temps_c[e->vsurf]), e->batt_low, e->rssi,
            e->n_direct, e->n_repeat, e->hop,
            (int)((now - e->last_seen_us) / 1000000), e->overheat);
    }
    xSemaphoreGive(s_lock);

    off += snprintf(buf + off, len > (size_t)off ? len - off : 0,
        "],\"heap_free\":%u,\"heap_min\":%u}",
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    return off;
}

#else  // !CONFIG_BT_NIMBLE_ENABLED — V2 (and any no-BT build): no-op stubs

void combustion_init(void)
{
    ESP_LOGI(TAG, "BLE not in this build; wireless probes disabled");
}

int combustion_status_json(char *buf, size_t len)
{
    return snprintf(buf, len, "{\"enabled\":false,\"probes\":[]}");
}

#endif
