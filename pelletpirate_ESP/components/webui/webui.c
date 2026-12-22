#include "webui.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_netif_sntp.h"
#include "cooklog.h"
#include "profiles.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mdns.h"
#include "grill_state.h"
#include "cookprog.h"
#include "nvs.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "hopper.h"
#include "combustion.h"
#include "sdkconfig.h"
#if CONFIG_IDF_TARGET_ESP32S3
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#endif

static const char *TAG = "webui";

static void start_webserver(void);

static httpd_handle_t s_server = NULL;
static int s_retry_count = 0;

// Connected WebSocket clients (socket fds; -1 = free slot). The table is
// mutated from httpd worker threads and read by ws_push_task — every
// access goes through the spinlock.
#define MAX_WS_CLIENTS 4
static int s_ws_fds[MAX_WS_CLIENTS] = { -1, -1, -1, -1 };
static portMUX_TYPE s_ws_mux = portMUX_INITIALIZER_UNLOCKED;

// Embedded dashboard page (see index.html in this component)
extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_end");

// --- Status JSON (shared by GET /api/status and the WS push) ---

static void json_escape(char *dst, int len, const char *src);

static int build_status_json(char *buf, int len)
{
    wifi_ap_record_t ap;
    int rssi = 0;
    char ssid_esc[40] = "";
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        rssi = ap.rssi;
        json_escape(ssid_esc, sizeof(ssid_esc), (const char *)ap.ssid);
    }

    char alarm_txt[72] = "";
    bool alarm = grill_state_alarm_active();
    if (alarm) grill_state_alarm_text(alarm_txt, sizeof(alarm_txt));
    int alarm_class = grill_state_alarm_class();  // before the state lock (takes it itself)

    grill_state_lock();
    grill_state_t *gs = grill_state_get();
    gs->wifi_rssi = rssi;

    // Shutdown burn-off countdown (seconds remaining; 0 outside Shutdown)
    int sd_rem = 0;
    if (gs->mode == GRILL_MODE_SHUTDOWN) {
        sd_rem = SHUTDOWN_BURNOFF_SEC -
                 (int)((uint32_t)(esp_timer_get_time() / 1000000ULL) -
                       gs->shutdown_start_time);
        if (sd_rem < 0) sd_rem = 0;
    }

    int n = snprintf(buf, len,
                     "{\"gt\":%.1f,\"grtd\":%.1f,\"tgt\":%d,\"mode\":\"%s\",\"rssi\":%d,"
                     "\"et\":%d,\"cs\":%lld,\"f\":%d,\"fl\":%d,\"a\":%d,\"ig\":%d,"
                     "\"al\":%d,\"alc\":%d,\"alt\":\"%s\",\"pv\":%lu,\"sd\":%d,"
                     "\"gj\":%d,\"ps\":%d,"
#if CONFIG_PELLETPIRATE_BOARD_V5
                     "\"pel\":%d,"
#endif
                     "\"fw\":\"%s\",\"ssid\":\"%s\",\"p\":[",
                     gs->grill_temp, gs->grill_rtd_temp, gs->grill_target,
                     grill_mode_name(gs->mode), rssi,
                     grill_state_get_elapsed_minutes(),
                     (long long)gs->cook_start_wall,
                     gs->fan_on ? 1 : 0, (int)(gs->fan_level * 100.0f + 0.5f),
                     gs->auger_on ? 1 : 0,
                     gs->igniter_on ? 1 : 0,
                     alarm ? 1 : 0, alarm_class, alarm_txt,
                     (unsigned long)profiles_revision(), sd_rem,
                     grill_state_get_grill_jack(), grill_state_get_pid_source(),
#if CONFIG_PELLETPIRATE_BOARD_V5
                     gs->hopper_pct,
#endif
                     esp_app_get_description()->version, ssid_esc);
    for (int i = 0; i < NUM_MEAT_PROBES && n < len; i++) {
        probe_state_t *p = &gs->probes[i];
        // al: per-probe alarm for card styling — 3 lost (red, grayed card),
        // 2 action (red), 1 goal (green)
        int pal = (gs->lost_alarm[i] == ALARM_ACTIVE)  ? 3
                : (gs->probe_alarm[i] == ALARM_ACTIVE) ? 2
                : (gs->goal_alarm[i] == ALARM_ACTIVE)  ? 1 : 0;
        n += snprintf(buf + n, len - n,
                      "%s{\"en\":%d,\"on\":%d,\"t\":%.1f,\"tg\":%d,\"es\":%d,"
                      "\"am\":%d,\"at\":\"%s\",\"fd\":\"%s\",\"al\":%d,\"st\":%d",
                      i ? "," : "", p->enabled ? 1 : 0, p->online ? 1 : 0,
                      p->current_temp,
                      (int)p->target_temp, grill_state_get_est_minutes(i),
                      (int)p->alarm_temp, p->alarm_type, p->food_type, pal,
                      (int)p->start_temp);
        if (i >= WIRELESS_SLOT_BASE && n < len) {
            n += snprintf(buf + n, len - n,
                          ",\"wn\":%u,\"rs\":%d,\"bl\":%d,\"ab\":%.1f,\"lk\":%u",
                          p->wnum, p->rssi, p->batt_low ? 1 : 0,
                          p->ambient_temp, p->link);
        }
        if (n < len) n += snprintf(buf + n, len - n, "}");
    }
    if (n < len) n += snprintf(buf + n, len - n, "]");
    grill_state_unlock();

    // Profile engine status (after releasing the state lock — the engine
    // has its own mutex)
    cookprog_status_t pg;
    cookprog_get_status(&pg);
    if (pg.running && n < len) {
        char nm[40], stx[80];
        json_escape(nm, sizeof(nm), pg.name);
        json_escape(stx, sizeof(stx), pg.step_text);
        n += snprintf(buf + n, len - n,
                      ",\"pg\":{\"n\":\"%s\",\"s\":%d,\"c\":%d,\"d\":%d,"
                      "\"pa\":%d,\"tx\":\"%s\"}",
                      nm, pg.step + 1, pg.step_count, pg.driver + 1,
                      pg.paused ? 1 : 0, stx);
    }
    if (n < len) n += snprintf(buf + n, len - n, "}");
    return n;
}

// --- HTTP handlers ---

static esp_err_t root_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    // The page ships inside the firmware: after an OTA a cached copy is a
    // stale UI talking to new endpoints — never let the browser keep one
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, (const char *)index_html_start,
                           index_html_end - index_html_start);
}

#define STATUS_JSON_MAX 2816   // grew with 8 probes + wireless fields; keep
                               // ws_push stack sized for this (see init)

static esp_err_t status_get_handler(httpd_req_t *req)
{
    char buf[STATUS_JSON_MAX];
    build_status_json(buf, sizeof(buf));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

// POST /api/grill-target — body is the plain target value, e.g. "230".
// Same clamps as the LCD digit editor; persists to NVS like the LCD does.
static esp_err_t target_post_handler(httpd_req_t *req)
{
    char body[16] = { 0 };
    int recv_len = req->content_len < (int)sizeof(body) - 1
                       ? req->content_len : (int)sizeof(body) - 1;
    int r = httpd_req_recv(req, body, recv_len);
    if (r <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }
    int t = atoi(body);
    if (t < TARGET_TEMP_MIN || t > TARGET_TEMP_MAX) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "target out of range");
        return ESP_FAIL;
    }

    grill_state_lock();
    grill_state_get()->grill_target = t;
    grill_state_save_to_nvs();
    grill_state_unlock();
    ESP_LOGI(TAG, "web: grill target set to %d", t);
    cooklog_event("web", "TARGET %d", t);

    return status_get_handler(req);
}

// POST /api/probe-target — body is "<probe 1-4> <target>", e.g. "2 165".
// Target 0 clears/disables the probe (same semantics as the LCD wizard,
// including clearing food and alarm); a nonzero target on a disabled
// probe re-enables it with its previous food/alarm settings.
static esp_err_t probe_post_handler(httpd_req_t *req)
{
    char body[24] = { 0 };
    int recv_len = req->content_len < (int)sizeof(body) - 1
                       ? req->content_len : (int)sizeof(body) - 1;
    int r = httpd_req_recv(req, body, recv_len);
    if (r <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }
    int idx = 0, t = -1;
    if (sscanf(body, "%d %d", &idx, &t) != 2 || idx < 1 || idx > NUM_MEAT_PROBES ||
        t < 0 || (t != 0 && (t < 100 || t > 499))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "want: <probe 1-8> <0|100-499>");
        return ESP_FAIL;
    }

    grill_state_lock();
    probe_state_t *p = &grill_state_get()->probes[idx - 1];
    bool tg_changed = ((float)t != p->target_temp);
    if (t == 0) {
        p->enabled = false;
        p->target_temp = 0;
        p->alarm_temp = 0;
        p->food_type[0] = '\0';
        p->alarm_type[0] = '\0';
        grill_state_probe_alarms_rearm(idx - 1, true, true);
    } else {
        p->enabled = true;
        p->target_temp = (float)t;
        // A changed goal is a new promise — the spent one-shot must ring
        // again at the NEW threshold (cook 2's silent-200s bug)
        if (tg_changed) grill_state_probe_alarms_rearm(idx - 1, true, false);
    }
    grill_state_save_to_nvs();
    grill_state_unlock();
    ESP_LOGI(TAG, "web: probe %d target set to %d", idx, t);
    cooklog_event("web", "PROBE %d target %d", idx, t);

    return status_get_handler(req);
}

// POST /api/probe-config — full probe setup matching the LCD wizard.
// Body is pipe-delimited: idx|target|alarm|food|alarmtype
// e.g. 2|203|165|Brisket|Wrap. Target 0 disables and clears everything
// (LCD semantics); alarm 0 clears the alarm and its type.
static esp_err_t probe_config_post_handler(httpd_req_t *req)
{
    char body[96] = { 0 };
    int recv_len = req->content_len < (int)sizeof(body) - 1
                       ? req->content_len : (int)sizeof(body) - 1;
    int r = httpd_req_recv(req, body, recv_len);
    if (r <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }

    // Split into 5 fields on '|', preserving empty fields
    char *f[5] = { body, NULL, NULL, NULL, NULL };
    int nf = 1;
    for (char *c = body; *c && nf < 5; c++) {
        if (*c == '|') { *c = '\0'; f[nf++] = c + 1; }
    }
    if (nf < 5) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "want: idx|target|alarm|food|alarmtype");
        return ESP_FAIL;
    }
    int idx = atoi(f[0]);
    int tg = atoi(f[1]);
    int am = atoi(f[2]);
    if (idx < 1 || idx > NUM_MEAT_PROBES ||
        (tg != 0 && (tg < 100 || tg > 499)) ||
        (am != 0 && (am < 100 || am > 499))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "value out of range");
        return ESP_FAIL;
    }

    grill_state_lock();
    probe_state_t *p = &grill_state_get()->probes[idx - 1];
    bool tg_changed = ((float)tg != p->target_temp);
    bool al_changed = ((float)am != p->alarm_temp) ||
                      (am != 0 && strcmp(p->alarm_type, f[4]) != 0);
    if (tg == 0) {
        p->enabled = false;
        p->target_temp = 0;
        p->alarm_temp = 0;
        p->food_type[0] = '\0';
        p->alarm_type[0] = '\0';
        grill_state_probe_alarms_rearm(idx - 1, true, true);
    } else {
        p->enabled = true;
        p->target_temp = (float)tg;
        strlcpy(p->food_type, f[3], sizeof(p->food_type));
        if (am == 0) {
            p->alarm_temp = 0;
            p->alarm_type[0] = '\0';
        } else {
            p->alarm_temp = (float)am;
            strlcpy(p->alarm_type, f[4], sizeof(p->alarm_type));
        }
        // Changed thresholds are new promises — spent one-shots re-arm
        grill_state_probe_alarms_rearm(idx - 1, tg_changed, al_changed);
    }
    grill_state_save_to_nvs();
    grill_state_unlock();
    ESP_LOGI(TAG, "web: probe %d configured (tg=%d am=%d food='%s' type='%s')",
             idx, tg, am, f[3], f[4]);
    cooklog_event("web", "PROBE %d cfg tg=%d al=%d %s/%s", idx, tg, am, f[3], f[4]);

    return status_get_handler(req);
}

// POST /api/mode — body is a mode token. Guards mirror the LCD exactly:
// start only from Off; cook modes and shutdown only when not Off/Ignite
// (the LCD grays out COOK MODE in those states); off always allowed.
static esp_err_t mode_post_handler(httpd_req_t *req)
{
    char body[16] = { 0 };
    int recv_len = req->content_len < (int)sizeof(body) - 1
                       ? req->content_len : (int)sizeof(body) - 1;
    int r = httpd_req_recv(req, body, recv_len);
    if (r <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }

    static const struct { const char *tok; grill_mode_t m; } map[] = {
        { "off",        GRILL_MODE_OFF },
        { "start",      GRILL_MODE_START },
        { "smoke",      GRILL_MODE_SMOKE },
        { "supersmoke", GRILL_MODE_SUPER_SMOKE },
        { "cook",       GRILL_MODE_COOK },
        { "keepwarm",   GRILL_MODE_KEEP_WARM },
        { "shutdown",   GRILL_MODE_SHUTDOWN },
        { "reignite",   GRILL_MODE_REIGNITE },
    };
    int found = -1;
    for (int i = 0; i < (int)(sizeof(map) / sizeof(map[0])); i++) {
        if (strncmp(body, map[i].tok, sizeof(body)) == 0) { found = i; break; }
    }
    if (found < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unknown mode");
        return ESP_FAIL;
    }
    grill_mode_t want = map[found].m;

    grill_state_lock();
    grill_state_t *gs = grill_state_get();
    grill_mode_t cur = gs->mode;

    bool ok;
    if (want == GRILL_MODE_OFF) {
        ok = true;
    } else if (want == GRILL_MODE_START) {
        ok = (cur == GRILL_MODE_OFF);
    } else {
        // cook modes, shutdown, reignite: same gate as the LCD COOK MODE menu
        ok = (cur != GRILL_MODE_OFF && cur != GRILL_MODE_START);
    }

    if (ok) {
        grill_state_apply_mode_locked(want);   // swaps cook/smoke targets
        if (want == GRILL_MODE_OFF) {
            gs->fan_on = false;
            gs->auger_on = false;
            gs->igniter_on = false;
        }
    }
    grill_state_unlock();

    if (!ok) {
        ESP_LOGW(TAG, "web: mode '%s' rejected (current %s)", body, grill_mode_name(cur));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not allowed in current mode");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "web: mode set to %s (was %s)", grill_mode_name(want), grill_mode_name(cur));
    cooklog_event("web", "MODE %s>%s", grill_mode_name(cur), grill_mode_name(want));
    return status_get_handler(req);
}

// POST /api/alarm-ack — acknowledge all active alarms (same as LCD hold)
static esp_err_t alarm_ack_post_handler(httpd_req_t *req)
{
    grill_state_alarm_ack();
    ESP_LOGI(TAG, "web: alarms acknowledged");
    cooklog_event("web", "ALARM ACK");
    return status_get_handler(req);
}

// GET /api/profiles — list saved cook profiles (newest first)
static esp_err_t profiles_get_handler(httpd_req_t *req)
{
    profile_info_t list[PROFILES_LIST_MAX];
    int count = profiles_list(list, PROFILES_LIST_MAX);
    char buf[640];
    int n = snprintf(buf, sizeof(buf), "[");
    for (int i = 0; i < count && n < (int)sizeof(buf) - 96; i++) {
        n += snprintf(buf + n, sizeof(buf) - n, "%s{\"f\":\"%s\",\"d\":\"%s\"}",
                      i ? "," : "", list[i].fname, list[i].display);
    }
    n += snprintf(buf + n, sizeof(buf) - n, "]");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

// POST /api/profile-save — snapshot current settings as a new profile
static esp_err_t profile_save_post_handler(httpd_req_t *req)
{
    char name[PROFILE_NAME_MAX];
    if (!profiles_save_current(name, sizeof(name))) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "web: profile saved: %s", name);
    cooklog_event("web", "PROFILE SAVE %s", name);
    return profiles_get_handler(req);
}

// POST /api/profile-load — body is the profile filename
static esp_err_t profile_load_post_handler(httpd_req_t *req)
{
    char body[PROFILE_NAME_MAX] = { 0 };
    int recv_len = req->content_len < (int)sizeof(body) - 1
                       ? req->content_len : (int)sizeof(body) - 1;
    int r = httpd_req_recv(req, body, recv_len);
    if (r <= 0 || !profiles_load(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "load failed");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "web: profile loaded: %s", body);
    cooklog_event("web", "PROFILE LOAD %s", body);
    return status_get_handler(req);
}

// POST /api/profile-delete — body is the profile filename
static esp_err_t profile_delete_post_handler(httpd_req_t *req)
{
    char body[PROFILE_NAME_MAX] = { 0 };
    int recv_len = req->content_len < (int)sizeof(body) - 1
                       ? req->content_len : (int)sizeof(body) - 1;
    int r = httpd_req_recv(req, body, recv_len);
    if (r <= 0 || !profiles_delete(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "delete failed");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "web: profile deleted: %s", body);
    cooklog_event("web", "PROFILE DELETE %s", body);
    return profiles_get_handler(req);
}

// GET /api/graph — rolling 1h temperature ring for the dashboard chart:
// {"iv":30,"g":[grill...],"t":[target...],"p":[[p1...],[p2...],[p3...],[p4...]]}
// Zeros mean no data (probe disabled / sensor fault) — client draws gaps.
static esp_err_t graph_get_handler(httpd_req_t *req)
{
    int count;
    static float grill[GRAPH_HISTORY_SIZE];
    static float probe[NUM_MEAT_PROBES][GRAPH_HISTORY_SIZE];
    static int16_t target[GRAPH_HISTORY_SIZE];

    grill_state_lock();
    grill_state_t *gs = grill_state_get();
    count = gs->graph_count;
    int start = (count >= GRAPH_HISTORY_SIZE) ? gs->graph_index : 0;
    for (int n = 0; n < count; n++) {
        int idx = (start + n) % GRAPH_HISTORY_SIZE;
        grill[n] = gs->graph_grill[idx];
        target[n] = gs->graph_target[idx];
        for (int p = 0; p < NUM_MEAT_PROBES; p++)
            probe[p][n] = gs->graph_probe[p][idx];
    }
    grill_state_unlock();

    // Stream in small chunks. The previous single 8KB malloc was the
    // largest avoidable transient on an already-tight heap (~30KB free
    // baseline) — enough to starve mDNS when a dashboard poll landed on
    // top of other activity.
    httpd_resp_set_type(req, "application/json");
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "{\"iv\":%d,\"g\":[", GRAPH_INTERVAL_SEC);
#define GRAPH_FLUSH() do { \
        if (n > (int)sizeof(buf) - 64) { \
            if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) return ESP_FAIL; \
            n = 0; \
        } \
    } while (0)
    for (int i = 0; i < count; i++) {
        n += snprintf(buf + n, sizeof(buf) - n, "%s%.1f", i ? "," : "", grill[i]);
        GRAPH_FLUSH();
    }
    n += snprintf(buf + n, sizeof(buf) - n, "],\"t\":[");
    GRAPH_FLUSH();
    for (int i = 0; i < count; i++) {
        n += snprintf(buf + n, sizeof(buf) - n, "%s%d", i ? "," : "", target[i]);
        GRAPH_FLUSH();
    }
    n += snprintf(buf + n, sizeof(buf) - n, "],\"p\":[");
    for (int p = 0; p < NUM_MEAT_PROBES; p++) {
        n += snprintf(buf + n, sizeof(buf) - n, "%s[", p ? "," : "");
        GRAPH_FLUSH();
        for (int i = 0; i < count; i++) {
            n += snprintf(buf + n, sizeof(buf) - n, "%s%.1f", i ? "," : "", probe[p][i]);
            GRAPH_FLUSH();
        }
        n += snprintf(buf + n, sizeof(buf) - n, "]");
        GRAPH_FLUSH();
    }
    n += snprintf(buf + n, sizeof(buf) - n, "]}");
#undef GRAPH_FLUSH
    if (n > 0 && httpd_resp_send_chunk(req, buf, n) != ESP_OK) return ESP_FAIL;
    return httpd_resp_send_chunk(req, NULL, 0);
}

// GET /api/log — list cook files; GET /api/log?f=<name> — stream one CSV
static esp_err_t log_get_handler(httpd_req_t *req)
{
    char query[80], fname[48];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "f", fname, sizeof(fname)) == ESP_OK) {
        if (strncmp(fname, "cook_", 5) != 0 || strchr(fname, '/') || strstr(fname, "..")) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad filename");
            return ESP_FAIL;
        }
        char path[64];
        snprintf(path, sizeof(path), "/lfs/%s", fname);
        FILE *file = fopen(path, "r");
        if (!file) {
            httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such log");
            return ESP_FAIL;
        }
        httpd_resp_set_type(req, "text/csv");
        char chunk[512];
        size_t n;
        while ((n = fread(chunk, 1, sizeof(chunk), file)) > 0) {
            if (httpd_resp_send_chunk(req, chunk, n) != ESP_OK) {
                fclose(file);
                httpd_resp_send_chunk(req, NULL, 0);
                return ESP_FAIL;
            }
        }
        fclose(file);
        return httpd_resp_send_chunk(req, NULL, 0);
    }

    // No query: list the cook files as JSON
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "[");
    DIR *dir = opendir("/lfs");
    if (dir) {
        struct dirent *de;
        bool first = true;
        while ((de = readdir(dir)) != NULL && n < (int)sizeof(buf) - 64) {
            if (strncmp(de->d_name, "cook_", 5) != 0) continue;
            char path[64];
            struct stat st = { 0 };
            snprintf(path, sizeof(path), "/lfs/%.40s", de->d_name);
            stat(path, &st);
            n += snprintf(buf + n, sizeof(buf) - n, "%s{\"n\":\"%.40s\",\"s\":%ld}",
                          first ? "" : ",", de->d_name, (long)st.st_size);
            first = false;
        }
        closedir(dir);
    }
    n += snprintf(buf + n, sizeof(buf) - n, "]");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

// --- Cook programs (profile engine, item 17) ---

// GET /api/programs — names; '*' prefix marks read-only factory templates
static esp_err_t prog_list_handler(httpd_req_t *req)
{
    char names[16][COOKPROG_NAME_MAX];
    int count = cookprog_list(names, 16);
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "[");
    for (int i = 0; i < count && n < (int)sizeof(buf) - 48; i++) {
        char esc[40];
        json_escape(esc, sizeof(esc), names[i]);
        n += snprintf(buf + n, sizeof(buf) - n, "%s\"%s\"", i ? "," : "", esc);
    }
    n += snprintf(buf + n, sizeof(buf) - n, "]");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

// GET /api/prog?f=<name> — raw program text (works for factory + user)
static esp_err_t prog_get_handler(httpd_req_t *req)
{
    char query[64], name[40];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "f", name, sizeof(name)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "want ?f=name");
        return ESP_FAIL;
    }
    const char *clean = (name[0] == '*') ? name + 1 : name;
    char text[1024];
    if (!cookprog_read(clean, text, sizeof(text))) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such program");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, text, HTTPD_RESP_USE_STRLEN);
}

// POST /api/prog-put — body "name\ncontent". Empty content deletes.
static esp_err_t prog_put_handler(httpd_req_t *req)
{
    char body[1152] = { 0 };
    int recv_len = req->content_len < (int)sizeof(body) - 1
                       ? req->content_len : (int)sizeof(body) - 1;
    int r = httpd_req_recv(req, body, recv_len);
    char *nl = r > 0 ? strchr(body, '\n') : NULL;
    if (!nl || nl == body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "want name\\ncontent");
        return ESP_FAIL;
    }
    *nl = '\0';
    if (!cookprog_write(body, nl + 1)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "rejected (factory template, bad name, or no valid steps)");
        return ESP_FAIL;
    }
    return prog_list_handler(req);
}

// POST /api/prog-run — body "name driver" (driver 1-4)
static esp_err_t prog_run_handler(httpd_req_t *req)
{
    char body[48] = { 0 };
    int recv_len = req->content_len < (int)sizeof(body) - 1
                       ? req->content_len : (int)sizeof(body) - 1;
    int r = httpd_req_recv(req, body, recv_len);
    char name[40] = "";
    int driver = 0;
    if (r <= 0 || sscanf(body, "%39s %d", name, &driver) != 2 ||
        driver < 1 || driver > NUM_MEAT_PROBES) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "want: <name> <driver 1-8>");
        return ESP_FAIL;
    }
    if (!cookprog_run(name, driver - 1, "web")) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "start failed (unknown program or one already running)");
        return ESP_FAIL;
    }
    return status_get_handler(req);
}

static esp_err_t prog_stop_handler(httpd_req_t *req)
{
    cookprog_stop("web");
    return status_get_handler(req);
}

static esp_err_t prog_resume_handler(httpd_req_t *req)
{
    if (!cookprog_resume_manual()) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "nothing paused");
        return ESP_FAIL;
    }
    return status_get_handler(req);
}

#if CONFIG_IDF_TARGET_ESP32S3
// --- Pushover (https://pushover.net) ---
// Real iOS/Android alerting: emergency priority repeats the alert every
// 30s until acknowledged on the phone and bypasses silent mode. Needs
// TLS, so S3 targets only. (ntfy, the old plain-HTTP fallback for the
// TLS-less V2 boards, was removed 2026-11 when V2 was retired.)

#define PO_USER_NVS_KEY  "po_user"
#define PO_TOKEN_NVS_KEY "po_token"

static char s_po_user[36] = "";
static char s_po_token[36] = "";

static void pushover_load(void)
{
    nvs_handle_t h;
    if (nvs_open("pelletpirate", NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_po_user);
        if (nvs_get_str(h, PO_USER_NVS_KEY, s_po_user, &len) != ESP_OK)
            s_po_user[0] = '\0';
        len = sizeof(s_po_token);
        if (nvs_get_str(h, PO_TOKEN_NVS_KEY, s_po_token, &len) != ESP_OK)
            s_po_token[0] = '\0';
        nvs_close(h);
    }
}

// Form-urlencode src into dst (message text rides in a form body)
static void form_escape(char *dst, int len, const char *src)
{
    static const char hex[] = "0123456789ABCDEF";
    int n = 0;
    for (; *src && n < len - 4; src++) {
        unsigned char c = (unsigned char)*src;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
            dst[n++] = c;
        } else if (c == ' ') {
            dst[n++] = '+';
        } else {
            dst[n++] = '%'; dst[n++] = hex[c >> 4]; dst[n++] = hex[c & 0xF];
        }
    }
    dst[n] = '\0';
}

// pri 2 = emergency (repeats every 30s until acknowledged, 1h max),
// 1 = high (breaks through quiet hours), 0 = normal. No sound param:
// every message plays the sound the user picked in the Pushover app
// (sender-specified sounds override app defaults, which read as broken).
// Returns true only on a confirmed HTTP 200 — anything else is undelivered.
static bool pushover_send_now(const char *msg, int pri)
{
    if (s_po_user[0] == '\0' || s_po_token[0] == '\0') return false;

    char esc[256];
    form_escape(esc, sizeof(esc), msg);
    char body[448];
    int n = snprintf(body, sizeof(body),
                     "token=%s&user=%s&title=PelletPirate&message=%s&priority=%d%s",
                     s_po_token, s_po_user, esc, pri,
                     pri >= 2 ? "&retry=30&expire=3600" : "");
    if (n <= 0 || n >= (int)sizeof(body)) return false;

    esp_http_client_config_t cfg = {
        .url = "https://api.pushover.net/1/messages.json",
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return false;
    esp_http_client_set_header(cli, "Content-Type",
                               "application/x-www-form-urlencoded");
    esp_http_client_set_post_field(cli, body, n);
    esp_err_t err = esp_http_client_perform(cli);
    int status = (err == ESP_OK) ? esp_http_client_get_status_code(cli) : -1;
    bool ok = (err == ESP_OK && status == 200);
    if (ok) {
        ESP_LOGI(TAG, "pushover push (pri %d): %s", pri, msg);
    } else {
        ESP_LOGW(TAG, "pushover FAILED (%s, HTTP %d): %s",
                 esp_err_to_name(err), status, msg);
    }
    esp_http_client_cleanup(cli);
    return ok;
}

// --- Push queue (cook-2 darkness fix, backlog item 12) ---
// A push is a PROMISE, not an attempt: sends are queued and retried with
// backoff, every outcome lands in the cook log ("the chef stepped out" must
// never be undiagnosable again), and the queue waits out low internal heap
// instead of burning a doomed TLS handshake on it (each handshake needs
// real headroom; cook 2 bottomed at 23.1KB and late goals went dark).
// Single-task discipline: enqueue + service run only in push_task.

#define PUSHQ_LEN        6
#define PUSHQ_MAX_TRIES  6
#define PUSH_HEAP_FLOOR  30000                 // internal bytes before trying TLS
#define PUSH_RETRY_US(tries) ((int64_t)(tries) * 20 * 1000000LL)

static bool push_configured(void);             // defined below

typedef struct {
    char msg[128];
    int pri;
    int tries;
} push_item_t;

static push_item_t s_pushq[PUSHQ_LEN];
static int s_pq_head = 0, s_pq_count = 0;
static int64_t s_pq_next_try_us = 0;

static void push_send(const char *msg, int pri)
{
    if (s_pq_count >= PUSHQ_LEN) {
        // Drop the OLDEST — the newest alarm is the one that matters
        cooklog_event("auto", "PUSH DROPPED (queue full): %.40s",
                      s_pushq[s_pq_head].msg);
        s_pq_head = (s_pq_head + 1) % PUSHQ_LEN;
        s_pq_count--;
    }
    push_item_t *it = &s_pushq[(s_pq_head + s_pq_count) % PUSHQ_LEN];
    strlcpy(it->msg, msg, sizeof(it->msg));
    it->pri = pri;
    it->tries = 0;
    s_pq_count++;
    s_pq_next_try_us = 0;   // fresh alarm: try on the next tick
}

static void push_queue_service(void)
{
    if (s_pq_count == 0 || !push_configured()) return;
    int64_t now = esp_timer_get_time();
    if (now < s_pq_next_try_us) return;

    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < PUSH_HEAP_FLOOR) {
        s_pq_next_try_us = now + 5 * 1000000LL;   // let the heap breathe
        return;
    }

    push_item_t *it = &s_pushq[s_pq_head];
    if (pushover_send_now(it->msg, it->pri)) {
        cooklog_event("auto", "PUSH OK: %.40s", it->msg);
        s_pq_head = (s_pq_head + 1) % PUSHQ_LEN;
        s_pq_count--;
        s_pq_next_try_us = now + 1500000LL;       // gentle pacing between sends
        return;
    }
    it->tries++;
    if (it->tries == 1) {
        cooklog_event("auto", "PUSH FAIL (retrying): %.40s", it->msg);
    }
    if (it->tries >= PUSHQ_MAX_TRIES) {
        cooklog_event("auto", "PUSH DROPPED after %d tries: %.40s",
                      it->tries, it->msg);
        s_pq_head = (s_pq_head + 1) % PUSHQ_LEN;
        s_pq_count--;
        s_pq_next_try_us = now + 2 * 1000000LL;
    } else {
        s_pq_next_try_us = now + PUSH_RETRY_US(it->tries);
    }
}
#endif // CONFIG_IDF_TARGET_ESP32S3

#if !CONFIG_IDF_TARGET_ESP32S3
// No push service on non-S3 targets
static void push_send(const char *msg, int pri) { (void)msg; (void)pri; }
#endif

static bool push_configured(void)
{
#if CONFIG_IDF_TARGET_ESP32S3
    return s_po_user[0] && s_po_token[0];
#else
    return false;
#endif
}

// Watch every alarm source for →ACTIVE transitions and push each one
// individually (the aggregate banner can mask a second alarm firing
// while a first is still up).
static void push_task(void *arg)
{
    alarm_state_t pv_probe[NUM_MEAT_PROBES] = { ALARM_IDLE };
    alarm_state_t pv_goal[NUM_MEAT_PROBES] = { ALARM_IDLE };
    alarm_state_t pv_lost[NUM_MEAT_PROBES] = { ALARM_IDLE };
    bool pv_batt[NUM_MEAT_PROBES] = { false };
    alarm_state_t pv_grill = ALARM_IDLE, pv_sensor = ALARM_IDLE, pv_pellet = ALARM_IDLE;
    alarm_state_t pv_prog = ALARM_IDLE, pv_pidsrc = ALARM_IDLE;
#if CONFIG_PELLETPIRATE_BOARD_V5
    int pv_hop_sev = 0;   // hopper tier severity: 0 none, 1 low, 2 critical
#endif

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
#if CONFIG_IDF_TARGET_ESP32S3
        push_queue_service();   // retries/backoff run even between alarms
#endif
        if (!push_configured()) continue;

        alarm_state_t probe[NUM_MEAT_PROBES], goal[NUM_MEAT_PROBES];
        alarm_state_t lost[NUM_MEAT_PROBES];
        bool batt[NUM_MEAT_PROBES];
        alarm_state_t grill_a, sensor_a, pellet_a, prog_a, pidsrc_a;
        float ptemp[NUM_MEAT_PROBES], gtemp;
        int gtarget;
        char food[NUM_MEAT_PROBES][16], atype[NUM_MEAT_PROBES][16];
        char plbl[NUM_MEAT_PROBES][8];
        char progtxt[48];
        grill_mode_t gmode_a;

        grill_state_lock();
        grill_state_t *gs = grill_state_get();
        for (int i = 0; i < NUM_MEAT_PROBES; i++) {
            probe[i] = gs->probe_alarm[i];
            goal[i] = gs->goal_alarm[i];
            lost[i] = gs->lost_alarm[i];
            batt[i] = gs->probes[i].online && gs->probes[i].batt_low;
            ptemp[i] = gs->probes[i].current_temp;
            strlcpy(food[i], gs->probes[i].food_type, sizeof(food[i]));
            strlcpy(atype[i], gs->probes[i].alarm_type, sizeof(atype[i]));
            grill_state_probe_label(i, plbl[i], sizeof(plbl[i]));
        }
        grill_a = gs->grill_alarm;
        sensor_a = gs->sensor_alarm;
        pellet_a = gs->pellet_alarm;
        prog_a = gs->prog_alarm;
        bool prog_green = gs->prog_alarm_green;
        pidsrc_a = gs->pidsrc_alarm;
        gmode_a = gs->mode;
        strlcpy(progtxt, gs->prog_alarm_text, sizeof(progtxt));
        gtemp = gs->grill_temp;
        gtarget = gs->grill_target;
#if CONFIG_PELLETPIRATE_BOARD_V5
        grill_mode_t gmode = gs->mode;
        int hop_alert = gs->hopper_alert;
        int hop_pct = gs->hopper_pct;
#endif
        grill_state_unlock();

        char msg[128];
        // Safety alarms = emergency priority: the cook is at stake
        if (sensor_a == ALARM_ACTIVE && pv_sensor != ALARM_ACTIVE) {
            push_send("GRILL SENSOR FAULT - forced shutdown burn-off", 2);
        }
        if (pellet_a == ALARM_ACTIVE && pv_pellet != ALARM_ACTIVE) {
            snprintf(msg, sizeof(msg), "CHECK PELLETS - auger max, temp falling (%dF)",
                     (int)gtemp);
            push_send(msg, 2);
        }
        if (grill_a == ALARM_ACTIVE && pv_grill != ALARM_ACTIVE) {
            snprintf(msg, sizeof(msg), "Grill temp drop: %dF (target %dF) - fire out?",
                     (int)gtemp, gtarget);
            push_send(msg, 2);
        }
        for (int i = 0; i < NUM_MEAT_PROBES; i++) {
            if (probe[i] == ALARM_ACTIVE && pv_probe[i] != ALARM_ACTIVE) {
                snprintf(msg, sizeof(msg), "%s %.15s %dF - %.15s!", plbl[i],
                         food[i][0] ? food[i] : "probe", (int)ptemp[i],
                         atype[i][0] ? atype[i] : "alarm");
                push_send(msg, 1);   // 4 AM wrap alarm: break quiet hours
            }
            if (goal[i] == ALARM_ACTIVE && pv_goal[i] != ALARM_ACTIVE) {
                snprintf(msg, sizeof(msg), "%.15s DONE! %s at %dF",
                         food[i][0] ? food[i] : "Probe", plbl[i], (int)ptemp[i]);
                push_send(msg, 1);
            }
            // Configured probe went dark mid-cook. High priority (breaks
            // quiet hours), NOT emergency: this is a meat probe, not the
            // safety chain — and a foil wrap can mute a wireless probe for
            // a minute. A siren-until-ack for that would be a 2 AM nuisance;
            // the red banner + re-push on the next dropout covers it.
            if (lost[i] == ALARM_ACTIVE && pv_lost[i] != ALARM_ACTIVE) {
                snprintf(msg, sizeof(msg), "%s %.15s probe LOST - %s", plbl[i],
                         food[i][0] ? food[i] : "",
                         i >= WIRELESS_SLOT_BASE ? "battery? out of range?"
                                                 : "unplugged?");
                push_send(msg, 1);
            }
            // Wireless battery-low: once per rising edge, cooking only
            if (batt[i] && !pv_batt[i] &&
                gmode_a != GRILL_MODE_OFF && gmode_a != GRILL_MODE_SHUTDOWN) {
                snprintf(msg, sizeof(msg), "%s battery LOW - charge after this cook",
                         plbl[i]);
                push_send(msg, 1);
            }
            pv_probe[i] = probe[i];
            pv_goal[i] = goal[i];
            pv_lost[i] = lost[i];
            pv_batt[i] = batt[i];
        }
        if (pidsrc_a == ALARM_ACTIVE && pv_pidsrc != ALARM_ACTIVE) {
            push_send("PID source lost - fell back to Grill RTD, cook continues", 2);
        }
        pv_pidsrc = pidsrc_a;
        // Program tasks ring once, then gently RE-RING every 5 minutes
        // until the done-press (user-tuned 12-22: a hot smoker doesn't wait
        // 15). Only red task/hold alarms nag — green completions are news,
        // not chores. The pit holds safely at the step the whole time.
        #define TASK_RERING_US (5LL * 60 * 1000000)
        static int64_t s_prog_ring_us = 0;
        if (prog_a == ALARM_ACTIVE && pv_prog != ALARM_ACTIVE) {
            snprintf(msg, sizeof(msg), "%.47s", progtxt);   // tasks + completions
            push_send(msg, 1);
            s_prog_ring_us = esp_timer_get_time();
        } else if (prog_a == ALARM_ACTIVE && !prog_green &&
                   esp_timer_get_time() - s_prog_ring_us >= TASK_RERING_US) {
            snprintf(msg, sizeof(msg), "REMINDER: %.47s", progtxt);
            push_send(msg, 1);
            s_prog_ring_us = esp_timer_get_time();
        }
#if CONFIG_PELLETPIRATE_BOARD_V5
        // Hopper gauge ladder: push on tier WORSENING, during a cook only
        // (dashboard % is always live; hysteresis/re-arm lives in hopper.c)
        {
            int sev = (hop_alert == 10) ? 2 : (hop_alert == 20) ? 1 : 0;
            bool cooking = (gmode != GRILL_MODE_OFF &&
                            gmode != GRILL_MODE_SHUTDOWN);
            if (sev > pv_hop_sev && cooking) {
                snprintf(msg, sizeof(msg),
                         sev == 2 ? "PELLETS CRITICAL: %d%% - refill now"
                                  : "PELLETS LOW: %d%% - top up soon",
                         hop_pct);
                push_send(msg, 1);
            }
            pv_hop_sev = sev;
        }
#endif
        pv_grill = grill_a;
        pv_sensor = sensor_a;
        pv_pellet = pellet_a;
        pv_prog = prog_a;
    }
}

#if CONFIG_IDF_TARGET_ESP32S3
// GET /api/pushover — stored keys; POST — "userkey\ntoken" (empty body
// disables) saved to NVS, then a test push
static esp_err_t pushover_get_handler(httpd_req_t *req)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"u\":\"%s\",\"k\":\"%s\"}", s_po_user, s_po_token);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t pushover_post_handler(httpd_req_t *req)
{
    char body[96] = { 0 };
    int recv_len = req->content_len < (int)sizeof(body) - 1
                       ? req->content_len : (int)sizeof(body) - 1;
    int r = httpd_req_recv(req, body, recv_len);
    if (r < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
        return ESP_FAIL;
    }
    char user[36] = "", token[36] = "";
    char *nl = strchr(body, '\n');
    if (nl) {
        *nl = '\0';
        strlcpy(user, body, sizeof(user));
        strlcpy(token, nl + 1, sizeof(token));
    }
    if ((user[0] == '\0') != (token[0] == '\0')) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "need both user key and app token");
        return ESP_FAIL;
    }
    // Pushover keys are strictly alphanumeric, 30 chars
    for (int i = 0; i < 2; i++) {
        for (const char *c = i ? token : user; *c; c++) {
            if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                  (*c >= '0' && *c <= '9'))) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                    "keys: letters and digits only");
                return ESP_FAIL;
            }
        }
    }
    strlcpy(s_po_user, user, sizeof(s_po_user));
    strlcpy(s_po_token, token, sizeof(s_po_token));
    nvs_handle_t h;
    if (nvs_open("pelletpirate", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, PO_USER_NVS_KEY, s_po_user);
        nvs_set_str(h, PO_TOKEN_NVS_KEY, s_po_token);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "pushover %s", s_po_user[0] ? "keys set" : "disabled");
    // Priority 1 so the test behaves like a real alert: plays the user's
    // high-priority sound and breaks through quiet hours (a pri-0 test is
    // silently swallowed by DND/quiet hours and reads as "button broken").
    // Direct send (not queued): the user is watching for the result NOW.
    if (s_po_user[0]) pushover_send_now("Test alert - you're connected!", 1);
    return pushover_get_handler(req);
}
#endif // CONFIG_IDF_TARGET_ESP32S3

#if CONFIG_PELLETPIRATE_BOARD_V5
// GET /api/hopper — live gauge reading + calibration state.
// POST /api/hopper — one command per request:
//   "depth=NNN"      hopper depth in tenths of an inch (60-180, 0 clears)
//   "capture=empty"  capture live mV as the EMPTY endpoint
//   "capture=full"   capture live mV as the FULL endpoint
//   "clear"          drop captured endpoints (back to depth curve)
static esp_err_t hopper_get_handler(httpd_req_t *req)
{
    int mv, pct, depth, emv, fmv;
    hopper_get_info(&mv, &pct, &depth, &emv, &fmv);
    char buf[112];
    snprintf(buf, sizeof(buf),
             "{\"mv\":%d,\"pct\":%d,\"depth\":%d,\"emv\":%d,\"fmv\":%d}",
             mv, pct, depth, emv, fmv);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t hopper_post_handler(httpd_req_t *req)
{
    char body[24] = { 0 };
    int recv_len = req->content_len < (int)sizeof(body) - 1
                       ? req->content_len : (int)sizeof(body) - 1;
    if (httpd_req_recv(req, body, recv_len) < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
        return ESP_FAIL;
    }
    esp_err_t err;
    if (strncmp(body, "depth=", 6) == 0) {
        err = hopper_set_depth(atoi(body + 6));
        if (err != ESP_OK) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "depth: 6.0-18.0 inches");
            return ESP_FAIL;
        }
    } else if (strcmp(body, "capture=empty") == 0 ||
               strcmp(body, "capture=full") == 0) {
        err = hopper_capture(body[8] == 'f');
        if (err != ESP_OK) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "no sensor reading - is the Sharp plugged in?");
            return ESP_FAIL;
        }
    } else if (strcmp(body, "clear") == 0) {
        hopper_clear_capture();
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unknown command");
        return ESP_FAIL;
    }
    return hopper_get_handler(req);
}
#endif // CONFIG_PELLETPIRATE_BOARD_V5

// GET /api/wireless — bound + discovered wireless probes (spec §3 admission
// model; ghosts never appear). {"enabled":false} on builds without BLE.
static esp_err_t combustion_get_handler(httpd_req_t *req)
{
    char buf[1536];
    combustion_status_json(buf, sizeof(buf));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

// POST /api/wireless — "activate <serial-hex>" binds a discovered probe to
// the next free W slot (one-tap ack); "forget <serial-hex>" releases it.
static esp_err_t wireless_post_handler(httpd_req_t *req)
{
    char body[32] = { 0 };
    int recv_len = req->content_len < (int)sizeof(body) - 1
                       ? req->content_len : (int)sizeof(body) - 1;
    if (httpd_req_recv(req, body, recv_len) <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }
    char cmd[12] = "";
    uint32_t serial = 0;
    if (sscanf(body, "%11s %" SCNx32, cmd, &serial) != 2 || serial == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "want: activate|forget <serial-hex>");
        return ESP_FAIL;
    }
    if (strcmp(cmd, "activate") == 0) {
        int slot = combustion_activate(serial);
        if (slot == -2) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "all 4 wireless slots in use - forget one first");
            return ESP_FAIL;
        }
        if (slot < 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "unknown probe (not heard directly yet)");
            return ESP_FAIL;
        }
        ESP_LOGI(TAG, "web: wireless %08lX activated (slot %d)",
                 (unsigned long)serial, slot);
    } else if (strcmp(cmd, "forget") == 0) {
        if (!combustion_forget(serial)) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not an active probe");
            return ESP_FAIL;
        }
        ESP_LOGI(TAG, "web: wireless %08lX forgotten", (unsigned long)serial);
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unknown command");
        return ESP_FAIL;
    }
    return combustion_get_handler(req);
}

// GET /api/pid-source — {"src":N} (0 = wired grill RTD, 4-7 = wireless slot)
// POST /api/pid-source — body is the slot number; only while Off.
static esp_err_t pid_source_get_handler(httpd_req_t *req)
{
    char buf[24];
    snprintf(buf, sizeof(buf), "{\"src\":%d}", grill_state_get_pid_source());
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t pid_source_post_handler(httpd_req_t *req)
{
    char body[8] = { 0 };
    int recv_len = req->content_len < (int)sizeof(body) - 1
                       ? req->content_len : (int)sizeof(body) - 1;
    if (httpd_req_recv(req, body, recv_len) <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }
    int src = atoi(body);
    if (!grill_state_set_pid_source(src)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "refused: grill must be Off, source 0 or 4-7");
        return ESP_FAIL;
    }
    cooklog_event("web", "PID SOURCE %d", src);
    return pid_source_get_handler(req);
}

// --- OTA firmware update ---
// POST /api/ota with the raw .bin as the body writes the next app slot and
// reboots. Refused while the grill is running unless ?force=1 — a forced
// mid-cook OTA reboots the controller for ~20s and relies on the power-loss
// auto-resume to pick the cook back up. GET /update serves the upload page.
// Bootloader rollback is enabled: if the new image dies before main.c marks
// it valid (60s of healthy uptime), the next boot reverts to this one.

static void ota_reboot_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1500));  // let the HTTP response reach the client
    esp_restart();
}

static esp_err_t ota_post_handler(httpd_req_t *req)
{
    grill_state_lock();
    grill_mode_t mode = grill_state_get()->mode;
    grill_state_unlock();

    char query[32] = "", fv[4] = "";
    bool force = false;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "force", fv, sizeof(fv)) == ESP_OK) {
        force = (fv[0] == '1');
    }
    if (mode != GRILL_MODE_OFF && !force) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "grill is running - stop it first (or use force)");
        return ESP_FAIL;
    }
    if (req->content_len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }

    const esp_partition_t *dst = esp_ota_get_next_update_partition(NULL);
    if (!dst) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no OTA partition");
        return ESP_FAIL;
    }
    if (req->content_len > (int)dst->size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "image larger than slot");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "OTA: %d bytes -> %s%s", req->content_len, dst->label,
             force ? " (FORCED while running)" : "");

    esp_ota_handle_t ota = 0;
    if (esp_ota_begin(dst, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota begin failed");
        return ESP_FAIL;
    }

    char *buf = malloc(4096);
    if (!buf) {
        esp_ota_abort(ota);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }
    int remaining = req->content_len;
    while (remaining > 0) {
        int want = remaining < 4096 ? remaining : 4096;
        int r = httpd_req_recv(req, buf, want);
        if (r <= 0) {
            free(buf);
            esp_ota_abort(ota);
            ESP_LOGE(TAG, "OTA: receive failed with %d bytes left", remaining);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "receive failed");
            return ESP_FAIL;
        }
        if (esp_ota_write(ota, buf, r) != ESP_OK) {
            free(buf);
            esp_ota_abort(ota);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "flash write failed");
            return ESP_FAIL;
        }
        remaining -= r;
    }
    free(buf);

    esp_err_t err = esp_ota_end(ota);   // validates the whole image
    if (err == ESP_OK) err = esp_ota_set_boot_partition(dst);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA: finalize failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "invalid image");
        return ESP_FAIL;
    }

    ESP_LOGW(TAG, "OTA complete -> %s, rebooting", dst->label);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":1}", HTTPD_RESP_USE_STRLEN);
    xTaskCreate(ota_reboot_task, "ota_reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

static const char UPDATE_HTML[] =
"<!doctype html><html><head><meta name=viewport content='width=device-width,initial-scale=1'>"
"<title>PelletPirate OTA</title></head>"
"<body style='font-family:sans-serif;background:#111;color:#eee;padding:20px'>"
"<h2>Firmware update</h2>"
"<p>Upload <code>pelletpirate_esp.bin</code>. Grill should be Off.</p>"
"<input type=file id=f accept='.bin'> <button onclick='up()'>Upload</button><br><br>"
"<label><input type=checkbox id=fc> force while cooking (brief reboot, cook auto-resumes)</label>"
"<p id=s></p>"
"<script>function up(){var f=document.getElementById('f').files[0];if(!f){s.textContent='pick a file';return}"
"var x=new XMLHttpRequest();x.open('POST','/api/ota'+(document.getElementById('fc').checked?'?force=1':''));"
"x.upload.onprogress=function(e){s.textContent='uploading '+Math.round(100*e.loaded/e.total)+'%'};"
"x.onload=function(){s.textContent=x.status==200?'OK — rebooting, give it ~30s':'FAILED: '+x.responseText};"
"x.onerror=function(){s.textContent='upload error'};x.send(f)}</script></body></html>";

static esp_err_t update_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, UPDATE_HTML, HTTPD_RESP_USE_STRLEN);
}

// --- SoftAP setup fallback ---
// If WiFi hasn't connected 25s after boot (wrong creds / new location),
// raise an open AP so a phone can configure WiFi at http://192.168.4.1.
// The AP drops a few seconds after the board joins a real network.

#define SETUP_AP_SSID "PelletPirate-Setup"

static bool s_ap_active = false;

static void set_ap_flag(bool on)
{
    grill_state_lock();
    grill_state_get()->wifi_ap_active = on;
    grill_state_unlock();
}

static void start_softap(void)
{
    if (s_ap_active) return;
    wifi_config_t ap = { 0 };
    strcpy((char *)ap.ap.ssid, SETUP_AP_SSID);
    ap.ap.ssid_len = strlen(SETUP_AP_SSID);
    ap.ap.channel = 1;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    ap.ap.max_connection = 2;
    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK ||
        esp_wifi_set_config(WIFI_IF_AP, &ap) != ESP_OK) {
        ESP_LOGE(TAG, "setup AP start failed");
        return;
    }
    s_ap_active = true;
    set_ap_flag(true);
    start_webserver();  // no-op if already up
    ESP_LOGI(TAG, "Setup AP up: '%s' -> http://192.168.4.1", SETUP_AP_SSID);
}

static void ap_stop_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(8000));  // let the AP client see the response
    esp_wifi_set_mode(WIFI_MODE_STA);
    s_ap_active = false;
    set_ap_flag(false);
    ESP_LOGI(TAG, "Setup AP stopped (station connected)");
    vTaskDelete(NULL);
}

static void ap_check_cb(void *arg)
{
    grill_state_lock();
    bool up = grill_state_get()->wifi_connected;
    grill_state_unlock();
    if (!up) start_softap();
    // Self-heal: AP beaconing with no server behind it (httpd_start hit a
    // transient failure) — retry on every tick until it sticks
    if (s_ap_active && !s_server) start_webserver();
    // Slow STA retry while in setup mode: one scan per tick keeps the AP
    // beacon stable enough for phones while still auto-recovering if the
    // real network comes back
    if (s_ap_active && !up) esp_wifi_connect();
}

// Apply new credentials shortly after replying so the HTTP response gets
// out before the radio reconfigures (vital when serving via the setup AP).
static char s_pending_ssid[33];
static char s_pending_pass[65];

static void wifi_apply_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(750));
    webui_wifi_set_credentials(s_pending_ssid, s_pending_pass);
    vTaskDelete(NULL);
}

// Copy src into dst escaping JSON-special characters (SSIDs are wild)
static void json_escape(char *dst, int len, const char *src)
{
    int n = 0;
    for (; *src && n < len - 3; src++) {
        if (*src == '"' || *src == '\\') dst[n++] = '\\';
        if ((unsigned char)*src < 0x20) continue;
        dst[n++] = *src;
    }
    dst[n] = '\0';
}

// GET /api/wifi-scan — list nearby networks (blocking, ~2s)
static esp_err_t wifi_scan_get_handler(httpd_req_t *req)
{
    webui_ap_t aps[12];
    int count = webui_wifi_scan(aps, 12);
    if (count < 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "scan failed");
        return ESP_FAIL;
    }
    char buf[768];
    int n = snprintf(buf, sizeof(buf), "[");
    for (int i = 0; i < count && n < (int)sizeof(buf) - 96; i++) {
        char esc[72];
        json_escape(esc, sizeof(esc), aps[i].ssid);
        n += snprintf(buf + n, sizeof(buf) - n, "%s{\"s\":\"%s\",\"r\":%d,\"x\":%d}",
                      i ? "," : "", esc, aps[i].rssi, aps[i].secure ? 1 : 0);
    }
    n += snprintf(buf + n, sizeof(buf) - n, "]");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

// POST /api/wifi-set — body is "ssid\npassword"; applied after the reply
static esp_err_t wifi_set_post_handler(httpd_req_t *req)
{
    char body[100] = { 0 };
    int recv_len = req->content_len < (int)sizeof(body) - 1
                       ? req->content_len : (int)sizeof(body) - 1;
    int r = httpd_req_recv(req, body, recv_len);
    char *nl = r > 0 ? strchr(body, '\n') : NULL;
    if (!nl || nl == body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "want ssid\\npass");
        return ESP_FAIL;
    }
    *nl = '\0';
    strlcpy(s_pending_ssid, body, sizeof(s_pending_ssid));
    strlcpy(s_pending_pass, nl + 1, sizeof(s_pending_pass));
    xTaskCreate(wifi_apply_task, "wifi_apply", 4096, NULL, 3, NULL);
    cooklog_event("web", "WIFI SET %s", s_pending_ssid);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":1}", HTTPD_RESP_USE_STRLEN);
}

// --- WebSocket ---

static void ws_client_add(int fd)
{
    bool added = false, present = false;
    portENTER_CRITICAL(&s_ws_mux);
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (s_ws_fds[i] == fd) present = true;
    }
    if (!present) {
        for (int i = 0; i < MAX_WS_CLIENTS; i++) {
            if (s_ws_fds[i] < 0) {
                s_ws_fds[i] = fd;
                added = true;
                break;
            }
        }
    }
    portEXIT_CRITICAL(&s_ws_mux);
    if (added) ESP_LOGI(TAG, "WS client connected (fd %d)", fd);
    else if (!present) ESP_LOGW(TAG, "WS client table full, fd %d not tracked", fd);
}

static void ws_client_remove(int fd)
{
    bool removed = false;
    portENTER_CRITICAL(&s_ws_mux);
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (s_ws_fds[i] == fd) {
            s_ws_fds[i] = -1;
            removed = true;
        }
    }
    portEXIT_CRITICAL(&s_ws_mux);
    if (removed) ESP_LOGI(TAG, "WS client disconnected (fd %d)", fd);
}

static esp_err_t ws_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        // Handshake complete — track the client for pushes
        ws_client_add(httpd_req_to_sockfd(req));
        return ESP_OK;
    }

    // Drain any incoming frame (we don't expect client data, but the
    // frame must be consumed; close frames unregister the client)
    httpd_ws_frame_t frame = { 0 };
    esp_err_t err = httpd_ws_recv_frame(req, &frame, 0);
    if (err != ESP_OK) return err;
    if (frame.type == HTTPD_WS_TYPE_CLOSE) {
        ws_client_remove(httpd_req_to_sockfd(req));
        return ESP_OK;
    }
    if (frame.len > 0 && frame.len < 126) {
        uint8_t payload[126];
        frame.payload = payload;
        httpd_ws_recv_frame(req, &frame, frame.len);
    }
    return ESP_OK;
}

// Push live status to all WS clients ~1/s; log heap every 60s
static void ws_push_task(void *arg)
{
    int tick = 0;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (!s_server) continue;

        char buf[STATUS_JSON_MAX];
        int len = build_status_json(buf, sizeof(buf));

        // Snapshot the table so sends happen outside the spinlock
        int fds[MAX_WS_CLIENTS];
        portENTER_CRITICAL(&s_ws_mux);
        for (int i = 0; i < MAX_WS_CLIENTS; i++) fds[i] = s_ws_fds[i];
        portEXIT_CRITICAL(&s_ws_mux);

        for (int i = 0; i < MAX_WS_CLIENTS; i++) {
            if (fds[i] < 0) continue;
            httpd_ws_frame_t frame = {
                .type = HTTPD_WS_TYPE_TEXT,
                .payload = (uint8_t *)buf,
                .len = len,
            };
            if (httpd_ws_send_frame_async(s_server, fds[i], &frame) != ESP_OK) {
                ws_client_remove(fds[i]);
            }
        }

        if (++tick >= 60) {
            tick = 0;
            // min-ever watermark is the number that matters: transient
            // spikes (scan buffers, chart polls) starve mDNS long before
            // the steady-state figure looks bad
            ESP_LOGI(TAG, "free heap: %lu bytes (min ever %lu)",
                     (unsigned long)esp_get_free_heap_size(),
                     (unsigned long)esp_get_minimum_free_heap_size());
        }
    }
}

static void start_webserver(void)
{
    if (s_server) return;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;
    config.max_uri_handlers = 40;  // default 8 silently drops extras; we register ~35
    config.stack_size = 8192;      // default 4k overflows in the wifi-scan handler

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        // ap_check_cb retries while the setup AP is up with no server
        ESP_LOGE(TAG, "httpd_start failed: %s (internal free %u, largest block %u)",
                 esp_err_to_name(err),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        s_server = NULL;
        return;
    }
    ESP_LOGI(TAG, "web server up (internal free %u, largest block %u)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    const httpd_uri_t root = {
        .uri = "/", .method = HTTP_GET, .handler = root_get_handler,
    };
    const httpd_uri_t status = {
        .uri = "/api/status", .method = HTTP_GET, .handler = status_get_handler,
    };
    const httpd_uri_t target = {
        .uri = "/api/grill-target", .method = HTTP_POST, .handler = target_post_handler,
    };
    const httpd_uri_t probe = {
        .uri = "/api/probe-target", .method = HTTP_POST, .handler = probe_post_handler,
    };
    const httpd_uri_t probe_cfg = {
        .uri = "/api/probe-config", .method = HTTP_POST, .handler = probe_config_post_handler,
    };
    const httpd_uri_t mode = {
        .uri = "/api/mode", .method = HTTP_POST, .handler = mode_post_handler,
    };
    const httpd_uri_t ack = {
        .uri = "/api/alarm-ack", .method = HTTP_POST, .handler = alarm_ack_post_handler,
    };
    const httpd_uri_t logs = {
        .uri = "/api/log", .method = HTTP_GET, .handler = log_get_handler,
    };
    const httpd_uri_t graph = {
        .uri = "/api/graph", .method = HTTP_GET, .handler = graph_get_handler,
    };
    const httpd_uri_t prof_list = {
        .uri = "/api/profiles", .method = HTTP_GET, .handler = profiles_get_handler,
    };
    const httpd_uri_t prof_save = {
        .uri = "/api/profile-save", .method = HTTP_POST, .handler = profile_save_post_handler,
    };
    const httpd_uri_t prof_load = {
        .uri = "/api/profile-load", .method = HTTP_POST, .handler = profile_load_post_handler,
    };
    const httpd_uri_t prof_delete = {
        .uri = "/api/profile-delete", .method = HTTP_POST, .handler = profile_delete_post_handler,
    };
    const httpd_uri_t wifi_scan = {
        .uri = "/api/wifi-scan", .method = HTTP_GET, .handler = wifi_scan_get_handler,
    };
    const httpd_uri_t wifi_set = {
        .uri = "/api/wifi-set", .method = HTTP_POST, .handler = wifi_set_post_handler,
    };
    const httpd_uri_t ws = {
        .uri = "/ws", .method = HTTP_GET, .handler = ws_handler,
        .is_websocket = true,
    };
    const httpd_uri_t ota = {
        .uri = "/api/ota", .method = HTTP_POST, .handler = ota_post_handler,
    };
    const httpd_uri_t update = {
        .uri = "/update", .method = HTTP_GET, .handler = update_get_handler,
    };
    const httpd_uri_t prog_ls = {
        .uri = "/api/programs", .method = HTTP_GET, .handler = prog_list_handler,
    };
    const httpd_uri_t prog_gt = {
        .uri = "/api/prog", .method = HTTP_GET, .handler = prog_get_handler,
    };
    const httpd_uri_t prog_pt = {
        .uri = "/api/prog-put", .method = HTTP_POST, .handler = prog_put_handler,
    };
    const httpd_uri_t prog_rn = {
        .uri = "/api/prog-run", .method = HTTP_POST, .handler = prog_run_handler,
    };
    const httpd_uri_t prog_sp = {
        .uri = "/api/prog-stop", .method = HTTP_POST, .handler = prog_stop_handler,
    };
    const httpd_uri_t prog_rs = {
        .uri = "/api/prog-resume", .method = HTTP_POST, .handler = prog_resume_handler,
    };
    httpd_register_uri_handler(s_server, &root);
    httpd_register_uri_handler(s_server, &status);
    httpd_register_uri_handler(s_server, &target);
    httpd_register_uri_handler(s_server, &probe);
    httpd_register_uri_handler(s_server, &probe_cfg);
    httpd_register_uri_handler(s_server, &mode);
    httpd_register_uri_handler(s_server, &ack);
    httpd_register_uri_handler(s_server, &logs);
    httpd_register_uri_handler(s_server, &graph);
    httpd_register_uri_handler(s_server, &prof_list);
    httpd_register_uri_handler(s_server, &prof_save);
    httpd_register_uri_handler(s_server, &prof_load);
    httpd_register_uri_handler(s_server, &prof_delete);
    httpd_register_uri_handler(s_server, &wifi_scan);
    httpd_register_uri_handler(s_server, &wifi_set);
    httpd_register_uri_handler(s_server, &ws);
    httpd_register_uri_handler(s_server, &ota);
    httpd_register_uri_handler(s_server, &update);
#if CONFIG_IDF_TARGET_ESP32S3
    const httpd_uri_t po_g = {
        .uri = "/api/pushover", .method = HTTP_GET, .handler = pushover_get_handler,
    };
    const httpd_uri_t po_p = {
        .uri = "/api/pushover", .method = HTTP_POST, .handler = pushover_post_handler,
    };
    httpd_register_uri_handler(s_server, &po_g);
    httpd_register_uri_handler(s_server, &po_p);
#endif
#if CONFIG_PELLETPIRATE_BOARD_V5
    const httpd_uri_t hop_g = {
        .uri = "/api/hopper", .method = HTTP_GET, .handler = hopper_get_handler,
    };
    const httpd_uri_t hop_p = {
        .uri = "/api/hopper", .method = HTTP_POST, .handler = hopper_post_handler,
    };
    httpd_register_uri_handler(s_server, &hop_g);
    httpd_register_uri_handler(s_server, &hop_p);
#endif
    const httpd_uri_t comb = {
        .uri = "/api/combustion", .method = HTTP_GET, .handler = combustion_get_handler,
    };
    const httpd_uri_t wless_g = {
        .uri = "/api/wireless", .method = HTTP_GET, .handler = combustion_get_handler,
    };
    const httpd_uri_t wless_p = {
        .uri = "/api/wireless", .method = HTTP_POST, .handler = wireless_post_handler,
    };
    const httpd_uri_t pidsrc_g = {
        .uri = "/api/pid-source", .method = HTTP_GET, .handler = pid_source_get_handler,
    };
    const httpd_uri_t pidsrc_p = {
        .uri = "/api/pid-source", .method = HTTP_POST, .handler = pid_source_post_handler,
    };
    httpd_register_uri_handler(s_server, &comb);
    httpd_register_uri_handler(s_server, &wless_g);
    httpd_register_uri_handler(s_server, &wless_p);
    httpd_register_uri_handler(s_server, &pidsrc_g);
    httpd_register_uri_handler(s_server, &pidsrc_p);
    httpd_register_uri_handler(s_server, &prog_ls);
    httpd_register_uri_handler(s_server, &prog_gt);
    httpd_register_uri_handler(s_server, &prog_pt);
    httpd_register_uri_handler(s_server, &prog_rn);
    httpd_register_uri_handler(s_server, &prog_sp);
    httpd_register_uri_handler(s_server, &prog_rs);
    ESP_LOGI(TAG, "HTTP server started (REST + WS + OTA + push + programs)");
}

// --- WiFi events ---

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        grill_state_lock();
        grill_state_get()->wifi_connected = false;
        grill_state_get()->wifi_ip[0] = '\0';
        grill_state_unlock();
        s_retry_count++;
        if (s_retry_count <= 5 || s_retry_count % 12 == 0) {
            ESP_LOGW(TAG, "WiFi disconnected, retrying (attempt %d)", s_retry_count);
        }
        // Keep retrying forever — the grill must never depend on WiFi,
        // but WiFi should recover on its own when the network returns.
        // Exception: while the setup AP is up, every connect attempt drags
        // the softAP beacon across channels during its scan and phones
        // can't see the SSID — ap_check_cb owns the slow retry cadence.
        if (!s_ap_active) esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        s_retry_count = 0;
        ESP_LOGI(TAG, "WiFi connected: " IPSTR, IP2STR(&event->ip_info.ip));
        grill_state_lock();
        grill_state_t *gs = grill_state_get();
        gs->wifi_connected = true;
        snprintf(gs->wifi_ip, sizeof(gs->wifi_ip), IPSTR, IP2STR(&event->ip_info.ip));
        grill_state_unlock();

        // Wall-clock time for cook-log timestamps
        static bool sntp_started = false;
        if (!sntp_started) {
            sntp_started = true;
            esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
            esp_netif_sntp_init(&sntp_cfg);
        }

        // Setup AP no longer needed once we're on a real network
        if (s_ap_active) {
            xTaskCreate(ap_stop_task, "ap_stop", 2560, NULL, 3, NULL);
        }

        start_webserver();
    }
}

// --- WiFi setup support (LCD Settings > WI-FI SETUP) ---

#define WIFI_NVS_NS "wificfg"

int webui_wifi_scan(webui_ap_t *out, int max)
{
    wifi_scan_config_t sc = { 0 };  // active scan, all channels
    esp_err_t err = esp_wifi_scan_start(&sc, true);
    bool paused_connect = false;
    if (err != ESP_OK) {
        // Unprovisioned boards sit in a connect-retry loop which blocks
        // scanning — pause it, scan, and resume the retries afterwards.
        esp_wifi_disconnect();
        paused_connect = true;
        vTaskDelay(pdMS_TO_TICKS(200));
        err = esp_wifi_scan_start(&sc, true);
    }
    if (err != ESP_OK) {
        if (paused_connect) esp_wifi_connect();
        return -1;
    }

    // ~80B per record — heap, not stack (httpd workers have small stacks)
    uint16_t num = 20;
    wifi_ap_record_t *recs = malloc(num * sizeof(wifi_ap_record_t));
    if (!recs) {
        esp_wifi_clear_ap_list();
        if (paused_connect) esp_wifi_connect();
        return -1;
    }
    esp_err_t rec_err = esp_wifi_scan_get_ap_records(&num, recs);
    if (paused_connect) esp_wifi_connect();
    if (rec_err != ESP_OK) {
        free(recs);
        return -1;
    }

    int count = 0;
    for (int i = 0; i < num; i++) {
        if (recs[i].ssid[0] == '\0') continue;
        int j;
        for (j = 0; j < count; j++) {
            if (strcmp(out[j].ssid, (const char *)recs[i].ssid) == 0) break;
        }
        if (j < count) {
            if (recs[i].rssi > out[j].rssi) out[j].rssi = recs[i].rssi;
            continue;
        }
        if (count >= max) continue;
        strlcpy(out[count].ssid, (const char *)recs[i].ssid, sizeof(out[count].ssid));
        out[count].rssi = recs[i].rssi;
        out[count].secure = (recs[i].authmode != WIFI_AUTH_OPEN);
        count++;
    }
    free(recs);

    for (int i = 0; i < count - 1; i++) {
        for (int j = i + 1; j < count; j++) {
            if (out[j].rssi > out[i].rssi) {
                webui_ap_t tmp = out[i];
                out[i] = out[j];
                out[j] = tmp;
            }
        }
    }
    ESP_LOGI(TAG, "WiFi scan: %d networks", count);
    return count;
}

void webui_wifi_set_credentials(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "ssid", ssid);
        nvs_set_str(h, "pass", pass);
        nvs_commit(h);
        nvs_close(h);
    } else {
        ESP_LOGE(TAG, "wifi creds NVS open failed");
    }

    wifi_config_t wc = { 0 };
    strlcpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, pass, sizeof(wc.sta.password));
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    s_retry_count = 0;

    ESP_LOGI(TAG, "WiFi credentials set, connecting to '%s'", ssid);
    // If connected, disconnect fires the event handler which reconnects
    // with the new config; if idle/retrying, connect directly (the extra
    // call is harmless either way).
    esp_wifi_disconnect();
    esp_wifi_connect();
}

// Overwrite Kconfig defaults with NVS credentials if WiFi setup saved any
static void wifi_load_nvs_creds(wifi_config_t *wc)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    char ssid[33], pass[65];
    size_t sl = sizeof(ssid), pl = sizeof(pass);
    if (nvs_get_str(h, "ssid", ssid, &sl) == ESP_OK && ssid[0]) {
        strlcpy((char *)wc->sta.ssid, ssid, sizeof(wc->sta.ssid));
        wc->sta.password[0] = '\0';
        if (nvs_get_str(h, "pass", pass, &pl) == ESP_OK) {
            strlcpy((char *)wc->sta.password, pass, sizeof(wc->sta.password));
        }
    }
    nvs_close(h);
}

void webui_init(void)
{
    // Local timezone for human-readable cook-log timestamps
    setenv("TZ", CONFIG_PELLETPIRATE_TZ, 1);
    tzset();

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK) { ESP_LOGE(TAG, "netif init failed"); return; }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop failed");
        return;
    }
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();  // for the SoftAP setup fallback

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) { ESP_LOGE(TAG, "wifi init failed: %s", esp_err_to_name(err)); return; }

    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                        &wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                        &wifi_event_handler, NULL, NULL);

    wifi_config_t wifi_config = { 0 };
    strlcpy((char *)wifi_config.sta.ssid, CONFIG_PELLETPIRATE_WIFI_SSID,
            sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, CONFIG_PELLETPIRATE_WIFI_PASSWORD,
            sizeof(wifi_config.sta.password));
    wifi_load_nvs_creds(&wifi_config);

    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    err = esp_wifi_start();
    if (err != ESP_OK) { ESP_LOGE(TAG, "wifi start failed: %s", esp_err_to_name(err)); return; }

    // mDNS: reachable as pelletpirate.local (iOS/macOS reliably; Android
    // often can't resolve .local — the LCD Settings screen shows the IP)
    if (mdns_init() == ESP_OK) {
        mdns_hostname_set("pelletpirate");
        mdns_instance_name_set("PelletPirate Grill Controller");
        ESP_LOGI(TAG, "mDNS: pelletpirate.local");
    } else {
        ESP_LOGW(TAG, "mDNS init failed (IP access still works)");
    }

    xTaskCreate(ws_push_task, "ws_push", 7168, NULL, 4, NULL);  // holds STATUS_JSON_MAX on stack

    // Phone push notifications on alarm transitions (Pushover, S3 only)
#if CONFIG_IDF_TARGET_ESP32S3
    pushover_load();
    // TLS handshake runs in this task — needs the extra stack
    xTaskCreate(push_task, "push", 8192, NULL, 3, NULL);
#endif

    // Raise the setup AP if we haven't connected within 25s of boot.
    // Periodic (not one-shot) so a failed httpd_start gets retried —
    // board 1 hit exactly that once and the provisioning page was dead.
    const esp_timer_create_args_t ap_timer_args = {
        .callback = ap_check_cb,
        .name = "ap_check",
    };
    esp_timer_handle_t ap_timer;
    if (esp_timer_create(&ap_timer_args, &ap_timer) == ESP_OK) {
        esp_timer_start_periodic(ap_timer, 25 * 1000000ULL);
    }

    ESP_LOGI(TAG, "WiFi station starting, SSID '%s'", (const char *)wifi_config.sta.ssid);
}
