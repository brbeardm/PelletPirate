// Combustion Inc wireless probe receiver — rung 2 (grill_state feeder).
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
// Ghost filter (admission-critical, spec §3): the WiFi Display's own MeatNet
// beacon parses as a plausible "probe" (ASCII serial like 30303154, sentinel
// temps) but only ever arrives as a NON-direct ad. A serial becomes
// admissible — eligible for the discovered list and for data — only after
// at least one direct (product type 1) ad, or if it was already activated.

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
#include "nvs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/ble_gap.h"
#include "grill_state.h"
#include "cooklog.h"

#define COMB_VENDOR_ID      0x09C7
#define COMB_PAYLOAD_MIN    22        // through battery/virtual byte
#define COMB_PTYPE_PROBE    1

#define MAX_TRACKED         8         // registry slots (fleet grows to 4)
#define LOG_PERIOD_MS       5000
#define FEED_PERIOD_MS      1000
// Patience ladder (user-tuned 2026-12-15): ads land every ~1-2s, so a 15s
// gap means the link is struggling (lid, foil wrap, body in the way) —
// show RECONNECTING, keep the last data, no alarm. Only a 75s gap goes
// LOST (gray card + alarm). A brisket wrap must not ring the phone.
#define LINK_RECON_SEC      15
#define LINK_LOST_SEC       75
#define DISCOVER_FRESH_SEC  120       // discovered list: heard this recently

// Passive scan duty cycle, units of 0.625 ms
#define SCAN_ITVL           480       // 300 ms
#define SCAN_WINDOW         80        // 50 ms

#define NVS_NS              "combw"   // bindings + sticky W numbers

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

// Activated bindings: wireless slot index 0-3 -> grill_state slot 4-7.
// serial 0 = free. wnum is the sticky user-facing W number.
typedef struct {
    uint32_t serial;
    uint8_t  wnum;
} comb_bind_t;
static comb_bind_t s_bind[NUM_WIRELESS_PROBES];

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

static int bind_slot_of(uint32_t serial)
{
    for (int i = 0; i < NUM_WIRELESS_PROBES; i++)
        if (s_bind[i].serial == serial) return i;
    return -1;
}

// Admissible = can be shown/activated/fed: heard direct at least once,
// or already activated (a bound probe temporarily reaching us only via
// the Display must keep flowing). Caller holds s_lock.
static bool admissible(const comb_probe_t *e)
{
    return e->n_direct > 0 || bind_slot_of(e->serial) >= 0;
}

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

// --- Bindings persistence -------------------------------------------------
// combw namespace: ser0..ser3 + wn0..wn3 (slot bindings). W numbers are
// DENSE over the currently configured set (user decision 2026-12-15,
// supersedes the forget-keeps-the-label reservation design): activation
// takes the lowest free W number, Forget releases it. First probe you add
// is always W1.

static void bind_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    for (int i = 0; i < NUM_WIRELESS_PROBES; i++) {
        char k[8];
        snprintf(k, sizeof(k), "ser%d", i);
        nvs_set_u32(h, k, s_bind[i].serial);
        snprintf(k, sizeof(k), "wn%d", i);
        nvs_set_u8(h, k, s_bind[i].wnum);
    }
    nvs_commit(h);
    nvs_close(h);
}

static void bind_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    for (int i = 0; i < NUM_WIRELESS_PROBES; i++) {
        char k[8];
        snprintf(k, sizeof(k), "ser%d", i);
        nvs_get_u32(h, k, &s_bind[i].serial);
        snprintf(k, sizeof(k), "wn%d", i);
        nvs_get_u8(h, k, &s_bind[i].wnum);
    }
    nvs_close(h);
}

// Lowest W number not used by a current binding. Caller holds s_lock.
static uint8_t lowest_free_wnum(void)
{
    for (uint8_t w = 1; w <= NUM_WIRELESS_PROBES; w++) {
        bool used = false;
        for (int i = 0; i < NUM_WIRELESS_PROBES; i++)
            if (s_bind[i].serial != 0 && s_bind[i].wnum == w) used = true;
        if (!used) return w;
    }
    return 0;   // all four in use (activate refuses before this matters)
}

int combustion_activate(uint32_t serial)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    comb_probe_t *e = NULL;
    for (int i = 0; i < s_reg_count; i++)
        if (s_reg[i].serial == serial) { e = &s_reg[i]; break; }
    if (!e || !admissible(e)) {       // unknown or ghost: never activatable
        xSemaphoreGive(s_lock);
        return -1;
    }
    if (bind_slot_of(serial) >= 0) {  // already active: idempotent
        int s = bind_slot_of(serial);
        xSemaphoreGive(s_lock);
        return WIRELESS_SLOT_BASE + s;
    }
    int slot = -1;
    for (int i = 0; i < NUM_WIRELESS_PROBES; i++)
        if (s_bind[i].serial == 0) { slot = i; break; }
    if (slot < 0) {
        xSemaphoreGive(s_lock);
        return -2;                    // concurrent-active cap (4) reached
    }
    uint8_t wn = lowest_free_wnum();  // dense: first probe added = W1
    s_bind[slot].serial = serial;
    s_bind[slot].wnum = wn;
    xSemaphoreGive(s_lock);

    bind_save();

    grill_state_lock();
    probe_state_t *p = &grill_state_get()->probes[WIRELESS_SLOT_BASE + slot];
    p->serial = serial;
    p->wnum = wn;
    p->online = false;                // feeder promotes it within a second
    grill_state_unlock();

    ESP_LOGI(TAG, "ACTIVATED %08" PRIX32 " as W%u (slot %d)",
             serial, wn, WIRELESS_SLOT_BASE + slot);
    cooklog_event("user", "WPROBE W%u ACTIVATED (%08" PRIX32 ")", wn, serial);
    return WIRELESS_SLOT_BASE + slot;
}

bool combustion_forget(uint32_t serial)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int slot = bind_slot_of(serial);
    uint8_t wn = (slot >= 0) ? s_bind[slot].wnum : 0;
    if (slot >= 0) {
        s_bind[slot].serial = 0;
        s_bind[slot].wnum = 0;
    }
    xSemaphoreGive(s_lock);
    if (slot < 0) return false;
    bind_save();

    int gslot = WIRELESS_SLOT_BASE + slot;
    // A forgotten probe can't stay the PID driver. While Off this is a
    // clean deselect; mid-cook it's a fallback (red alarm, copper takes over).
    if (grill_state_get_pid_source() == gslot) {
        if (!grill_state_set_pid_source(0))
            grill_state_pid_source_fallback();
    }

    grill_state_lock();
    probe_state_t *p = &grill_state_get()->probes[gslot];
    p->enabled = false;
    p->online = false;
    p->serial = 0;
    p->wnum = 0;
    p->target_temp = 0;
    p->alarm_temp = 0;
    p->food_type[0] = '\0';
    p->alarm_type[0] = '\0';
    grill_state_save_to_nvs();
    grill_state_unlock();

    ESP_LOGI(TAG, "FORGOT W%u (%08" PRIX32 ")", wn, serial);
    cooklog_event("user", "WPROBE W%u FORGOTTEN", wn);
    return true;
}

// --- Feeder: registry -> grill_state, staleness, events, PID fallback -----

static void feed_task(void *arg)
{
    bool prev_online[NUM_WIRELESS_PROBES] = { false };
    bool prev_batt[NUM_WIRELESS_PROBES] = { false };

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(FEED_PERIOD_MS));
        int64_t now = esp_timer_get_time();

        for (int i = 0; i < NUM_WIRELESS_PROBES; i++) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            uint32_t serial = s_bind[i].serial;
            uint8_t wnum = s_bind[i].wnum;
            comb_probe_t snap = { 0 };
            bool have = false;
            if (serial != 0) {
                for (int r = 0; r < s_reg_count; r++) {
                    if (s_reg[r].serial == serial) {
                        snap = s_reg[r];
                        have = true;
                        break;
                    }
                }
            }
            xSemaphoreGive(s_lock);

            int gslot = WIRELESS_SLOT_BASE + i;
            int64_t age_us = have ? (now - snap.last_seen_us) : INT64_MAX;
            uint8_t link = (age_us < LINK_RECON_SEC * 1000000LL) ? LINK_FRESH
                         : (age_us < LINK_LOST_SEC * 1000000LL)  ? LINK_RECON
                                                                 : LINK_LOST;
            bool online = (link != LINK_LOST);

            grill_mode_t mode;
            grill_state_lock();
            grill_state_t *gs = grill_state_get();
            probe_state_t *p = &gs->probes[gslot];
            mode = gs->mode;
            p->serial = serial;
            p->wnum = wnum;
            p->online = online;
            p->link = (serial != 0) ? link : LINK_LOST;
            if (online) {
                p->rssi = snap.rssi;
                p->batt_low = snap.batt_low;
                if (snap.mode == 0) {   // Normal mode only — Instant Read /
                                        // Error ads are presence, not data
                    p->current_temp = c_to_f(snap.temps_c[snap.vcore]);
                    p->ambient_temp = c_to_f(snap.temps_c[snap.vamb]);
                }
            }
            grill_state_unlock();

            // Lifecycle events (outside the state lock; cooklog takes it)
            if (serial != 0 && online != prev_online[i]) {
                cooklog_event("auto", "WPROBE W%u %s", wnum,
                              online ? "JOINED" : "LOST");
            }
            bool batt = online && snap.batt_low;
            if (batt && !prev_batt[i]) {
                cooklog_event("auto", "WPROBE W%u BATT LOW", wnum);
            }
            prev_online[i] = (serial != 0) ? online : false;
            prev_batt[i] = batt;

            // Wireless PID source stale mid-run -> instant copper fallback.
            // (While Off, a probe going back on the charger is normal life,
            // not a safety event — no alarm.)
            if (!online && mode != GRILL_MODE_OFF &&
                grill_state_get_pid_source() == gslot) {
                if (grill_state_pid_source_fallback()) {
                    cooklog_event("auto",
                                  "PID SOURCE W%u LOST - fell back to Grill RTD",
                                  wnum);
                }
            }
        }
    }
}

// 5 s soak logger: per-probe parse + ad rates + heap (bench record keeper)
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
        bool adm[MAX_TRACKED];
        for (int i = 0; i < n; i++) adm[i] = admissible(&s_reg[i]);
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
                "hop=%u age=%ds%s%s",
                e->serial, e->probe_num, mode_name(e->mode),
                c_to_f(e->temps_c[e->vcore]), e->vcore + 1,
                c_to_f(e->temps_c[e->vamb]), e->vamb + 1,
                c_to_f(e->temps_c[e->vsurf]), e->vsurf + 1,
                e->batt_low ? "LOW" : "OK", e->rssi, dps, rps,
                e->hop, age_s, e->overheat ? " OVERHEAT" : "",
                adm[i] ? "" : " GHOST");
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
    bind_load();

    // Restore sticky identities into grill_state before the first ad so the
    // UIs can label configured-but-not-yet-seen wireless probes correctly
    grill_state_lock();
    for (int i = 0; i < NUM_WIRELESS_PROBES; i++) {
        probe_state_t *p = &grill_state_get()->probes[WIRELESS_SLOT_BASE + i];
        p->serial = s_bind[i].serial;
        p->wnum = s_bind[i].wnum;
        p->online = false;
    }
    grill_state_unlock();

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
    xTaskCreate(feed_task, "comb_feed", 4096, NULL, 4, NULL);
}

// --- Enumeration + JSON ----------------------------------------------------

static void fill_info(combustion_probe_info_t *o, const comb_probe_t *e,
                      int slot, uint8_t wnum, int64_t now)
{
    memset(o, 0, sizeof(*o));
    o->slot = slot;
    o->wnum = wnum;
    if (e) {
        o->serial = e->serial;
        o->core_f = c_to_f(e->temps_c[e->vcore]);
        o->ambient_f = c_to_f(e->temps_c[e->vamb]);
        o->rssi = e->rssi;
        o->batt_low = e->batt_low;
        o->online = (now - e->last_seen_us) < LINK_LOST_SEC * 1000000LL;
        o->age_s = (int)((now - e->last_seen_us) / 1000000);
    } else {
        o->age_s = -1;
    }
}

int combustion_get_bound(combustion_probe_info_t *out, int max)
{
    int64_t now = esp_timer_get_time();
    int count = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < NUM_WIRELESS_PROBES && count < max; i++) {
        if (s_bind[i].serial == 0) continue;
        comb_probe_t *e = NULL;
        for (int r = 0; r < s_reg_count; r++)
            if (s_reg[r].serial == s_bind[i].serial) { e = &s_reg[r]; break; }
        fill_info(&out[count], e, WIRELESS_SLOT_BASE + i, s_bind[i].wnum, now);
        out[count].serial = s_bind[i].serial;   // even if never seen this boot
        count++;
    }
    xSemaphoreGive(s_lock);
    return count;
}

int combustion_get_discovered(combustion_probe_info_t *out, int max)
{
    int64_t now = esp_timer_get_time();
    int count = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < s_reg_count && count < max; i++) {
        comb_probe_t *e = &s_reg[i];
        if (!admissible(e)) continue;                    // ghost filter
        if (bind_slot_of(e->serial) >= 0) continue;      // already active
        if ((now - e->last_seen_us) > DISCOVER_FRESH_SEC * 1000000LL) continue;
        // wnum = what the next tap WILL assign (lowest free, dense labels)
        fill_info(&out[count], e, -1, lowest_free_wnum(), now);
        count++;
    }
    xSemaphoreGive(s_lock);
    return count;
}

int combustion_status_json(char *buf, size_t len)
{
    combustion_probe_info_t bound[NUM_WIRELESS_PROBES], found[MAX_TRACKED];
    int nb = combustion_get_bound(bound, NUM_WIRELESS_PROBES);
    int nf = combustion_get_discovered(found, MAX_TRACKED);

    int off = snprintf(buf, len, "{\"enabled\":true,\"bound\":[");
    for (int i = 0; i < nb; i++) {
        combustion_probe_info_t *o = &bound[i];
        off += snprintf(buf + off, len > (size_t)off ? len - off : 0,
            "%s{\"slot\":%d,\"wn\":%u,\"sn\":\"%08" PRIX32 "\",\"core\":%.1f,"
            "\"amb\":%.1f,\"rssi\":%d,\"bl\":%d,\"on\":%d,\"age\":%d}",
            i ? "," : "", o->slot, o->wnum, o->serial,
            o->core_f, o->ambient_f, o->rssi,
            o->batt_low ? 1 : 0, o->online ? 1 : 0, o->age_s);
    }
    off += snprintf(buf + off, len > (size_t)off ? len - off : 0,
                    "],\"found\":[");
    for (int i = 0; i < nf; i++) {
        combustion_probe_info_t *o = &found[i];
        off += snprintf(buf + off, len > (size_t)off ? len - off : 0,
            "%s{\"sn\":\"%08" PRIX32 "\",\"wn\":%u,\"core\":%.1f,"
            "\"rssi\":%d,\"age\":%d}",
            i ? "," : "", o->serial, o->wnum, o->core_f, o->rssi, o->age_s);
    }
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
    return snprintf(buf, len,
                    "{\"enabled\":false,\"bound\":[],\"found\":[]}");
}

int combustion_activate(uint32_t serial) { (void)serial; return -1; }
bool combustion_forget(uint32_t serial) { (void)serial; return false; }
int combustion_get_bound(combustion_probe_info_t *out, int max)
{ (void)out; (void)max; return 0; }
int combustion_get_discovered(combustion_probe_info_t *out, int max)
{ (void)out; (void)max; return 0; }

#endif
