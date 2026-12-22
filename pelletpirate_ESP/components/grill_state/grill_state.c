#include "grill_state.h"
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"

static const char *TAG = "grill_state";
#define NVS_NAMESPACE "pelletpirate"

static grill_state_t s_state;
static SemaphoreHandle_t s_mutex;

static const char *mode_names[] = {
    [GRILL_MODE_OFF]         = "Off",
    [GRILL_MODE_START]       = "Ignite",
    [GRILL_MODE_SMOKE]       = "Smoke",
    [GRILL_MODE_SUPER_SMOKE] = "Super Smoke",
    [GRILL_MODE_COOK]        = "Cook",
    [GRILL_MODE_KEEP_WARM]   = "Keep Warm",
    [GRILL_MODE_SHUTDOWN]    = "Shutdown",
    [GRILL_MODE_REIGNITE]    = "Re-Ignite",
};

// Get current time in seconds (monotonic)
static uint32_t now_sec(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000ULL);
}

static void grill_jack_load_from_nvs(void);
static void pid_source_load_from_nvs(void);

void grill_state_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    memset(&s_state, 0, sizeof(s_state));

    // Initialize NVS
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    // Defaults
    s_state.mode = GRILL_MODE_OFF;
    s_state.grill_temp = 87.0f;
    s_state.grill_rtd_temp = 87.0f;
    s_state.grill_target = 225;
    s_state.hopper_pct = -1;   // no sensor until the hopper task says so
    s_state.hopper_mv = -1;

    // Try to load saved settings from NVS
    grill_state_load_from_nvs();
    grill_jack_load_from_nvs();
    pid_source_load_from_nvs();

    // cook_start_time stays 0 until the actuator sees the mode leave OFF
    // (grill_state_cook_started); ET/EST and history are per-cook.
    s_state.last_history_time = now_sec();
    ESP_LOGI(TAG, "Grill state initialized, target=%d", s_state.grill_target);
}

grill_state_t *grill_state_get(void)
{
    return &s_state;
}

void grill_state_lock(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
}

void grill_state_unlock(void)
{
    xSemaphoreGive(s_mutex);
}

const char *grill_mode_name(grill_mode_t mode)
{
    if (mode >= 0 && mode < GRILL_MODE_COUNT) {
        return mode_names[mode];
    }
    return "Unknown";
}

// --- Per-mode targets ------------------------------------------------------
// grill_target always holds the ACTIVE domain's value; these shadow the
// inactive one. Defaults: smoke 170 (inside the smolder engine's physics
// envelope — it cannot hold a loaded winter pit much above that).

#define SMOKE_TARGET_DEFAULT 170

static int s_smoke_target = SMOKE_TARGET_DEFAULT;
static int s_cook_target_shadow = 225;   // cook-domain value while in smoke

static bool mode_in_smoke_domain(grill_mode_t m)
{
    return m == GRILL_MODE_SMOKE || m == GRILL_MODE_SUPER_SMOKE;
}

void grill_state_apply_mode_locked(grill_mode_t m)
{
    bool was = mode_in_smoke_domain(s_state.mode);
    bool is  = mode_in_smoke_domain(m);
    if (!was && is) {
        s_cook_target_shadow = s_state.grill_target;
        s_state.grill_target = s_smoke_target;
    } else if (was && !is) {
        s_smoke_target = s_state.grill_target;   // smoke edits stick
        s_state.grill_target = s_cook_target_shadow;
    }
    s_state.mode = m;
}

void grill_state_apply_mode(grill_mode_t m)
{
    grill_state_lock();
    grill_state_apply_mode_locked(m);
    grill_state_unlock();
}

void grill_state_cook_started(void)
{
    // Caller must hold the lock. Marks the cook start and resets per-cook
    // probe baselines so ET/EST reflect this cook, not the last one.
    s_state.cook_start_time = now_sec();
    s_state.last_history_time = now_sec();
    // Wall clock for display/log continuity — only if it wasn't already
    // restored by the power-loss resume path (which sets it first)
    if (s_state.cook_start_wall == 0) {
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        s_state.cook_start_wall = (tm.tm_year + 1900 >= 2020) ? (int64_t)now : 0;
    }
    for (int i = 0; i < NUM_MEAT_PROBES; i++) {
        s_state.probes[i].start_temp = s_state.probes[i].current_temp;
        s_state.probes[i].history_count = 0;
        s_state.probes[i].history_index = 0;
        // One-shot alarms (action + goal) get a fresh life each cook
        s_state.probe_alarm[i] = ALARM_IDLE;
        s_state.goal_alarm[i] = ALARM_IDLE;
        s_state.lost_alarm[i] = ALARM_IDLE;
        // Lost-alarm gate: only probes seen online THIS cook can be "lost"
        s_state.probes[i].seen_cook = s_state.probes[i].online;
    }
    s_state.pellet_alarm = ALARM_IDLE;
}

void grill_state_cook_ended(void)
{
    // Caller must hold the lock.
    s_state.cook_start_time = 0;
    s_state.cook_start_wall = 0;
}

void grill_state_record_history(void)
{
    // Caller must hold the lock (ui_dashboard calls this inside its
    // locked update pass).
    uint32_t t = now_sec();
    if (s_state.cook_start_time == 0) return;
    if (t - s_state.last_history_time < TEMP_HISTORY_INTERVAL_SEC) return;

    s_state.last_history_time = t;

    for (int i = 0; i < NUM_MEAT_PROBES; i++) {
        if (!s_state.probes[i].enabled) continue;

        s_state.probes[i].temp_history[s_state.probes[i].history_index] =
            s_state.probes[i].current_temp;
        s_state.probes[i].history_index =
            (s_state.probes[i].history_index + 1) % TEMP_HISTORY_SIZE;
        if (s_state.probes[i].history_count < TEMP_HISTORY_SIZE)
            s_state.probes[i].history_count++;
    }
}

void grill_state_graph_record(void)
{
    // Caller must hold the lock. Runs continuously (preheat is data too).
    uint32_t t = now_sec();
    if (s_state.graph_count > 0 &&
        t - s_state.last_graph_time < GRAPH_INTERVAL_SEC) return;
    s_state.last_graph_time = t;

    int idx = s_state.graph_index;
    s_state.graph_grill[idx] = s_state.grill_temp;
    // Target is recorded even when Off — its trend over the cook shows how
    // the pitmaster managed the fire, and it must always be on the chart.
    s_state.graph_target[idx] = (int16_t)s_state.grill_target;
    for (int i = 0; i < NUM_MEAT_PROBES; i++) {
        // Dynamic roster: any reporting probe charts (configured or not).
        // FRESH only — a stale/reconnecting slot holds its last reading,
        // which must chart as a gap, not as live data.
        probe_state_t *p = &s_state.probes[i];
        s_state.graph_probe[i][idx] =
            (p->link == LINK_FRESH) ? p->current_temp : 0.0f;
    }
    s_state.graph_index = (idx + 1) % GRAPH_HISTORY_SIZE;
    if (s_state.graph_count < GRAPH_HISTORY_SIZE) s_state.graph_count++;
}

int grill_state_get_est_minutes(int probe_idx)
{
    if (probe_idx < 0 || probe_idx >= NUM_MEAT_PROBES) return -1;

    probe_state_t *p = &s_state.probes[probe_idx];
    if (!p->enabled || p->target_temp <= 0) return -1;
    if (p->history_count < 3) return -1;  // need at least 15 minutes of data
    if (p->current_temp >= p->target_temp) return 0;  // already done

    // Rolling average: calculate rate from oldest to newest sample in history
    // Oldest sample is at (history_index) if buffer is full, or at 0 if not
    int oldest_idx;
    if (p->history_count >= TEMP_HISTORY_SIZE) {
        oldest_idx = p->history_index;  // circular: next write pos = oldest
    } else {
        oldest_idx = 0;
    }
    int newest_idx = (p->history_index - 1 + TEMP_HISTORY_SIZE) % TEMP_HISTORY_SIZE;

    float oldest_temp = p->temp_history[oldest_idx];
    float newest_temp = p->temp_history[newest_idx];
    float temp_change = newest_temp - oldest_temp;

    // Time span of the history window
    float minutes_span = (float)(p->history_count - 1) * (TEMP_HISTORY_INTERVAL_SEC / 60.0f);
    if (minutes_span <= 0) return -1;

    // Rate in degrees per minute
    float rate = temp_change / minutes_span;

    // Stall gets its own return value: "9:53 remaining" computed from a
    // 2.5F/hr crawl is honest math but useless prediction — the UI shows
    // "stall" instead of an absurd number.
    if (rate <= 0.05f) return -2;  // less than 3°F/hour = stalled

    // Remaining degrees
    float remaining = p->target_temp - p->current_temp;

    // Estimated minutes
    int est = (int)(remaining / rate);
    if (est < 0) est = 0;
    if (est > 5999) est = 5999;  // cap at 99:59

    return est;
}

int grill_state_next_goal_minutes(int *probe_idx)
{
    // Soonest upcoming goal across enabled probes that haven't reached
    // theirs yet. Caller must hold the lock (same as get_est_minutes).
    int best = -1;
    for (int i = 0; i < NUM_MEAT_PROBES; i++) {
        probe_state_t *p = &s_state.probes[i];
        if (!p->enabled || p->target_temp <= 0) continue;
        if (p->current_temp <= 0 || p->current_temp >= p->target_temp) continue;
        int est = grill_state_get_est_minutes(i);
        if (est >= 0 && (best < 0 || est < best)) {
            best = est;
            if (probe_idx) *probe_idx = i;
        }
    }
    return best;
}

int grill_state_get_elapsed_minutes(void)
{
    if (s_state.cook_start_time == 0) return 0;
    // Prefer wall clock when we have a synced cook-start timestamp: it
    // survives power-loss resume (monotonic time restarts at reboot and
    // would lie about a cook that began before the outage).
    if (s_state.cook_start_wall > 0) {
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        if (tm.tm_year + 1900 >= 2020 && (int64_t)now > s_state.cook_start_wall) {
            return (int)(((int64_t)now - s_state.cook_start_wall) / 60);
        }
    }
    uint32_t elapsed = now_sec() - s_state.cook_start_time;
    return (int)(elapsed / 60);
}

// --- Alarm engine ---

static bool mode_is_cooking(grill_mode_t m)
{
    // Modes where the grill is expected to hold temperature — the only
    // modes where a temp-drop alarm is meaningful. START/REIGNITE are
    // still climbing; OFF/SHUTDOWN are supposed to fall.
    return m == GRILL_MODE_SMOKE || m == GRILL_MODE_SUPER_SMOKE ||
           m == GRILL_MODE_COOK || m == GRILL_MODE_KEEP_WARM;
}

void grill_state_alarms_update(void)
{
    grill_state_lock();

    // Probe alarms (action, RED) and goal alerts (target reached, GREEN).
    // Both are ONE-SHOT: fire once, ack retires them (ALARM_DONE) until
    // the next cook — a probe pulled from wrapped meat into hot pit air
    // must not re-ring for an act already performed. Both stand down
    // entirely outside cooking modes (probes dangling in burn-off air
    // read pit temp, not meat). current_temp == 0 = fault, never fire.
    bool cooking = mode_is_cooking(s_state.mode);
    for (int i = 0; i < NUM_MEAT_PROBES; i++) {
        probe_state_t *p = &s_state.probes[i];

        // Unified lifecycle: a probe joining mid-cook (ribs at hour 3)
        // anchors its own progress baseline at join time; a CONFIGURED
        // probe going dark mid-cook rings the lost alarm — it never
        // silently vanishes. Unconfigured probes come and go quietly.
        if (s_state.cook_start_time != 0 && p->online && !p->seen_cook) {
            p->seen_cook = true;
            p->start_temp = p->current_temp;
            p->history_count = 0;
            p->history_index = 0;
        }
        if (!cooking) {
            s_state.lost_alarm[i] = ALARM_IDLE;
        } else if (p->enabled && p->seen_cook) {
            if (!p->online && s_state.lost_alarm[i] == ALARM_IDLE) {
                s_state.lost_alarm[i] = ALARM_ACTIVE;
                ESP_LOGE(TAG, "ALARM: probe %d (%s) LOST mid-cook",
                         i + 1, p->food_type[0] ? p->food_type : "probe");
            } else if (p->online && s_state.lost_alarm[i] != ALARM_IDLE) {
                s_state.lost_alarm[i] = ALARM_IDLE;   // recovered — re-arm
            }
        }

        if (!cooking || !p->enabled || !p->online || p->current_temp <= 0) {
            if (!cooking) {
                s_state.probe_alarm[i] = ALARM_IDLE;
                s_state.goal_alarm[i] = ALARM_IDLE;
            }
            continue;
        }
        if (s_state.probe_alarm[i] == ALARM_IDLE &&
            p->alarm_temp > 0 && p->current_temp >= p->alarm_temp) {
            s_state.probe_alarm[i] = ALARM_ACTIVE;
            ESP_LOGW(TAG, "ALARM: probe %d reached %.0fF (alarm %.0fF, type '%s')",
                     i + 1, p->current_temp, p->alarm_temp, p->alarm_type);
        }
        if (s_state.goal_alarm[i] == ALARM_IDLE &&
            p->target_temp > 0 && p->current_temp >= p->target_temp) {
            s_state.goal_alarm[i] = ALARM_ACTIVE;
            ESP_LOGW(TAG, "GOAL: probe %d (%s) reached %.0fF (goal %.0fF)",
                     i + 1, p->food_type, p->current_temp, p->target_temp);
        }
    }

    // Grill temp-drop alarm: only meaningful in holding modes, and only
    // after the grill has actually reached the target band once (so it
    // never fires during warm-up). Mirrors the Photon tempMonitorOn logic.
    static int s_drop_prev_target = -1;
    static uint32_t s_drop_below_since = 0;
    if (!mode_is_cooking(s_state.mode)) {
        s_state.grill_alarm = ALARM_IDLE;
        s_state.grill_reached_band = false;
        s_drop_below_since = 0;
    } else {
        float t = s_state.grill_temp;
        float target = (float)s_state.grill_target;
        bool inband = (t > 0 && t >= target - GRILL_INBAND_F);

        // The flag must be honest about WHICH target's band was reached:
        // raising 225->250 at 220F used to fire "temp drop" instantly on
        // stale evidence. On any target change, re-evaluate against the
        // NEW target; a large raise clears the flag (climb phase, alarm
        // silent until the new band is genuinely reached) and retires an
        // active alarm whose premise the move just invalidated.
        if (s_state.grill_target != s_drop_prev_target) {
            s_drop_prev_target = s_state.grill_target;
            s_state.grill_reached_band = inband;
            s_drop_below_since = 0;
            if (!inband && s_state.grill_alarm == ALARM_ACTIVE) {
                ESP_LOGI(TAG, "temp-drop alarm cleared: target moved to %d, re-arming at band",
                         s_state.grill_target);
                s_state.grill_alarm = ALARM_IDLE;
            }
        }

        if (inband) {
            s_state.grill_reached_band = true;
            if (s_state.grill_alarm != ALARM_IDLE) {
                // Recovered into band — the drop is over, whether the user
                // acked it or never saw it. Re-arm silently.
                s_state.grill_alarm = ALARM_IDLE;
            }
        }
        // Deliberate lid-open (tending) stands the drop alarm down and resets
        // the dwell — the actuator flags it on a fast drop it knows control
        // can't have caused. A genuinely dead fire still rings once the grace
        // lapses and the flame-out shutdown remains the hard backstop.
        bool tending = (s_state.tend_until_sec != 0 &&
                        now_sec() < s_state.tend_until_sec);
        // Dwell: a lid-open or wind gust dips 30-40F and recovers well
        // inside a minute; only a sustained drop fires the alarm.
        if (!tending && s_state.grill_reached_band && t > 0 && t < target - GRILL_DROP_BAND_F) {
            if (s_drop_below_since == 0) {
                s_drop_below_since = now_sec();
            } else if (now_sec() - s_drop_below_since >= GRILL_DROP_DWELL_S &&
                       s_state.grill_alarm == ALARM_IDLE) {
                s_state.grill_alarm = ALARM_ACTIVE;
                ESP_LOGE(TAG, "ALARM: grill temp %.0fF, %ds below target %d band — fire out?",
                         t, GRILL_DROP_DWELL_S, s_state.grill_target);
            }
        } else {
            s_drop_below_since = 0;
        }
    }

    grill_state_unlock();
}

bool grill_state_alarm_active(void)
{
    bool active = false;
    grill_state_lock();
    if (s_state.grill_alarm == ALARM_ACTIVE) active = true;
    if (s_state.sensor_alarm == ALARM_ACTIVE) active = true;
    if (s_state.pellet_alarm == ALARM_ACTIVE) active = true;
    if (s_state.prog_alarm == ALARM_ACTIVE) active = true;
    if (s_state.pidsrc_alarm == ALARM_ACTIVE) active = true;
    for (int i = 0; i < NUM_MEAT_PROBES && !active; i++) {
        if (s_state.probe_alarm[i] == ALARM_ACTIVE) active = true;
        if (s_state.goal_alarm[i] == ALARM_ACTIVE) active = true;
        if (s_state.lost_alarm[i] == ALARM_ACTIVE) active = true;
    }
    grill_state_unlock();
    return active;
}

bool grill_state_alarm_text(char *buf, int len)
{
    bool found = false;
    grill_state_lock();

    // Priority: safety > fuel > pit > probe action > goal (good news last)
    if (s_state.sensor_alarm == ALARM_ACTIVE) {
        snprintf(buf, len, "GRILL SENSOR FAULT - SHUTTING DOWN");
        found = true;
    } else if (s_state.pellet_alarm == ALARM_ACTIVE) {
        snprintf(buf, len, "CHECK PELLETS - auger max, temp falling");
        found = true;
    } else if (s_state.grill_alarm == ALARM_ACTIVE) {
        snprintf(buf, len, "GRILL TEMP DROP: %.0f\xC2\xB0""F (target %d\xC2\xB0""F)",
                 s_state.grill_temp, s_state.grill_target);
        found = true;
    } else if (s_state.pidsrc_alarm == ALARM_ACTIVE) {
        snprintf(buf, len, "PID SOURCE LOST - back on Grill RTD");
        found = true;
    } else if (s_state.prog_alarm == ALARM_ACTIVE && !s_state.prog_alarm_green) {
        snprintf(buf, len, "%s", s_state.prog_alarm_text);
        found = true;
    } else {
        for (int i = 0; i < NUM_MEAT_PROBES && !found; i++) {
            if (s_state.lost_alarm[i] == ALARM_ACTIVE) {
                char lbl[8];
                grill_state_probe_label(i, lbl, sizeof(lbl));
                probe_state_t *p = &s_state.probes[i];
                snprintf(buf, len, "%s %s LOST - %s", lbl,
                         p->food_type[0] ? p->food_type : "probe",
                         i >= WIRELESS_SLOT_BASE ? "battery? range?" : "unplugged?");
                found = true;
            }
        }
        for (int i = 0; i < NUM_MEAT_PROBES && !found; i++) {
            if (s_state.probe_alarm[i] == ALARM_ACTIVE) {
                probe_state_t *p = &s_state.probes[i];
                char lbl[8];
                grill_state_probe_label(i, lbl, sizeof(lbl));
                if (p->alarm_type[0] != '\0') {
                    snprintf(buf, len, "%s: %.0f\xC2\xB0""F - %s!",
                             lbl, p->current_temp, p->alarm_type);
                } else {
                    snprintf(buf, len, "%s ALARM: %.0f\xC2\xB0""F",
                             lbl, p->current_temp);
                }
                found = true;
            }
        }
        for (int i = 0; i < NUM_MEAT_PROBES && !found; i++) {
            if (s_state.goal_alarm[i] == ALARM_ACTIVE) {
                probe_state_t *p = &s_state.probes[i];
                char lbl[8];
                grill_state_probe_label(i, lbl, sizeof(lbl));
                snprintf(buf, len, "%s DONE! %s at %.0f\xC2\xB0""F",
                         p->food_type[0] ? p->food_type : "PROBE", lbl,
                         p->current_temp);
                found = true;
            }
        }
        if (!found && s_state.prog_alarm == ALARM_ACTIVE) {   // green program notice
            snprintf(buf, len, "%s", s_state.prog_alarm_text);
            found = true;
        }
    }

    grill_state_unlock();
    return found;
}

int grill_state_alarm_class(void)
{
    int cls = ALARM_CLASS_NONE;
    grill_state_lock();
    bool red = (s_state.grill_alarm == ALARM_ACTIVE) ||
               (s_state.sensor_alarm == ALARM_ACTIVE) ||
               (s_state.pellet_alarm == ALARM_ACTIVE) ||
               (s_state.pidsrc_alarm == ALARM_ACTIVE) ||
               (s_state.prog_alarm == ALARM_ACTIVE && !s_state.prog_alarm_green);
    bool green = (s_state.prog_alarm == ALARM_ACTIVE && s_state.prog_alarm_green);
    for (int i = 0; i < NUM_MEAT_PROBES; i++) {
        if (s_state.probe_alarm[i] == ALARM_ACTIVE) red = true;
        if (s_state.lost_alarm[i] == ALARM_ACTIVE) red = true;
        if (s_state.goal_alarm[i] == ALARM_ACTIVE) green = true;
    }
    grill_state_unlock();
    if (red) cls = ALARM_CLASS_RED;
    else if (green) cls = ALARM_CLASS_GREEN;
    return cls;
}

void grill_state_probe_alarms_rearm(int idx, bool goal, bool action)
{
    // Caller holds the lock. If the probe already sits past the NEW
    // threshold, the alarm fires on the next alarms_update pass — that's
    // correct: the goal IS reached.
    if (idx < 0 || idx >= NUM_MEAT_PROBES) return;
    if (goal) s_state.goal_alarm[idx] = ALARM_IDLE;
    if (action) s_state.probe_alarm[idx] = ALARM_IDLE;
}

void grill_state_alarm_ack(void)
{
    grill_state_lock();
    // Condition-based alarms re-arm when their condition clears
    if (s_state.grill_alarm == ALARM_ACTIVE) s_state.grill_alarm = ALARM_ACKED;
    if (s_state.sensor_alarm == ALARM_ACTIVE) s_state.sensor_alarm = ALARM_ACKED;
    if (s_state.pellet_alarm == ALARM_ACTIVE) s_state.pellet_alarm = ALARM_ACKED;
    if (s_state.prog_alarm == ALARM_ACTIVE) s_state.prog_alarm = ALARM_ACKED;  // gate pass
    // PID fallback notice is one-shot: the fallback already happened and
    // control is safe on copper — nothing to re-ring about.
    if (s_state.pidsrc_alarm == ALARM_ACTIVE) s_state.pidsrc_alarm = ALARM_DONE;
    // One-shot alarms are spent: the alarm did its job (wrap performed,
    // meat pulled) — it must not re-ring when the probe dips during
    // handling and climbs again. Fresh life at the next cook.
    for (int i = 0; i < NUM_MEAT_PROBES; i++) {
        if (s_state.probe_alarm[i] == ALARM_ACTIVE) s_state.probe_alarm[i] = ALARM_DONE;
        if (s_state.goal_alarm[i] == ALARM_ACTIVE) s_state.goal_alarm[i] = ALARM_DONE;
        // Lost is condition-based: acked, re-arms when the probe recovers
        if (s_state.lost_alarm[i] == ALARM_ACTIVE) s_state.lost_alarm[i] = ALARM_ACKED;
    }
    grill_state_unlock();
    ESP_LOGI(TAG, "Alarms acknowledged");
}

esp_err_t grill_state_save_to_nvs(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS open failed: %s", esp_err_to_name(err));
        return err;
    }

    // Accumulate the first failure — a partial save must not report success
    esp_err_t worst = ESP_OK;
#define NVS_CHECK(call) do { \
        esp_err_t e_ = (call); \
        if (e_ != ESP_OK && worst == ESP_OK) worst = e_; \
    } while (0)

    // Persist by DOMAIN, not by what's active: saving while in a smoke mode
    // must not overwrite the stored cook target with 170 (and vice versa)
    bool in_smoke = mode_in_smoke_domain(s_state.mode);
    NVS_CHECK(nvs_set_i32(handle, "grill_target",
                          in_smoke ? s_cook_target_shadow : s_state.grill_target));
    NVS_CHECK(nvs_set_i32(handle, "smoke_tgt",
                          in_smoke ? s_state.grill_target : s_smoke_target));

    for (int i = 0; i < NUM_MEAT_PROBES; i++) {
        char key[16];
        probe_state_t *p = &s_state.probes[i];

        snprintf(key, sizeof(key), "p%d_en", i);
        NVS_CHECK(nvs_set_u8(handle, key, p->enabled ? 1 : 0));

        snprintf(key, sizeof(key), "p%d_tgt", i);
        NVS_CHECK(nvs_set_i32(handle, key, (int32_t)p->target_temp));

        snprintf(key, sizeof(key), "p%d_alm", i);
        NVS_CHECK(nvs_set_i32(handle, key, (int32_t)p->alarm_temp));

        snprintf(key, sizeof(key), "p%d_food", i);
        NVS_CHECK(nvs_set_str(handle, key, p->food_type));

        snprintf(key, sizeof(key), "p%d_atyp", i);
        NVS_CHECK(nvs_set_str(handle, key, p->alarm_type));
    }
#undef NVS_CHECK

    esp_err_t cerr = nvs_commit(handle);
    if (worst == ESP_OK) worst = cerr;
    nvs_close(handle);

    if (worst == ESP_OK) {
        ESP_LOGI(TAG, "Settings saved to NVS");
    } else {
        ESP_LOGE(TAG, "NVS save FAILED (%s) — settings will not survive reboot",
                 esp_err_to_name(worst));
    }
    return worst;
}

void grill_state_load_from_nvs(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "No saved settings found, using defaults");

        // First boot defaults
        s_state.grill_target = 225;
        for (int i = 0; i < NUM_MEAT_PROBES; i++) {
            s_state.probes[i].enabled = false;
            s_state.probes[i].target_temp = 0;
            s_state.probes[i].alarm_temp = 0;
            strncpy(s_state.probes[i].food_type, "", sizeof(s_state.probes[i].food_type));
            strncpy(s_state.probes[i].alarm_type, "", sizeof(s_state.probes[i].alarm_type));
        }
        return;
    }

    // Load grill target (cook domain) + the smoke-domain target
    int32_t target = 225;
    nvs_get_i32(handle, "grill_target", &target);
    s_state.grill_target = (int)target;
    s_cook_target_shadow = (int)target;   // sane fallback for domain swaps
    int32_t stgt = SMOKE_TARGET_DEFAULT;
    nvs_get_i32(handle, "smoke_tgt", &stgt);
    if (stgt >= TARGET_TEMP_MIN && stgt <= TARGET_TEMP_MAX)
        s_smoke_target = (int)stgt;

    // Load each probe
    for (int i = 0; i < NUM_MEAT_PROBES; i++) {
        char key[16];
        probe_state_t *p = &s_state.probes[i];

        snprintf(key, sizeof(key), "p%d_en", i);
        uint8_t en = 0;
        nvs_get_u8(handle, key, &en);
        p->enabled = (en != 0);

        snprintf(key, sizeof(key), "p%d_tgt", i);
        int32_t tgt = 0;
        nvs_get_i32(handle, key, &tgt);
        p->target_temp = (float)tgt;

        snprintf(key, sizeof(key), "p%d_alm", i);
        int32_t alm = 0;
        nvs_get_i32(handle, key, &alm);
        p->alarm_temp = (float)alm;

        snprintf(key, sizeof(key), "p%d_food", i);
        size_t len = sizeof(p->food_type);
        if (nvs_get_str(handle, key, p->food_type, &len) != ESP_OK)
            p->food_type[0] = '\0';

        snprintf(key, sizeof(key), "p%d_atyp", i);
        len = sizeof(p->alarm_type);
        if (nvs_get_str(handle, key, p->alarm_type, &len) != ESP_OK)
            p->alarm_type[0] = '\0';
    }

    nvs_close(handle);
    ESP_LOGI(TAG, "Settings loaded from NVS, target=%d", s_state.grill_target);
}

// --- Grill jack assignment (Settings > GRILL JACK) ---
// Which physical TRS jack carries the pit RTD. All five jacks are wired
// identically, so this is purely a mapping choice. Guarded: the grill
// channel drives PID/igniter-inhibit/fault-shutdown, so remapping is only
// allowed while the grill is Off, and applied atomically by temp_task.

static int s_grill_jack = 0;   // 0-4 = panel jacks P1-P5, default P1

int grill_state_get_grill_jack(void)
{
    return s_grill_jack;
}

bool grill_state_set_grill_jack(int jack)
{
    if (jack < 0 || jack > 4) return false;
    grill_state_lock();
    bool off = (s_state.mode == GRILL_MODE_OFF);
    if (off) s_grill_jack = jack;
    grill_state_unlock();
    if (!off) {
        ESP_LOGW(TAG, "grill jack change refused — grill is running");
        return false;
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "grill_jack", (uint8_t)jack);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "grill RTD assigned to probe jack P%d", jack + 1);
    return true;
}

static void grill_jack_load_from_nvs(void)
{
    nvs_handle_t h;
    uint8_t j = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "grill_jack", &j);
        nvs_close(h);
    }
    s_grill_jack = (j <= 4) ? (int)j : 0;
}

void grill_state_probe_label(int idx, char *buf, int len)
{
    if (idx < 0 || idx >= NUM_MEAT_PROBES) {
        snprintf(buf, len, "?");
        return;
    }
    if (idx >= WIRELESS_SLOT_BASE) {
        uint8_t wn = s_state.probes[idx].wnum;
        if (wn > 0) snprintf(buf, len, "W%u", wn);
        else snprintf(buf, len, "W?");
        return;
    }
    // Wired: slot -> physical panel jack, skipping the grill jack (same
    // mapping temp_task applies). Default gj=0: slots 0-3 = P2-P5.
    int gj = s_grill_jack;
    int jack = -1;
    for (int j = 0, k = 0; j < 5; j++) {
        if (j == gj) continue;
        if (k == idx) { jack = j; break; }
        k++;
    }
    snprintf(buf, len, "P%d", jack + 1);
}

// --- PID Control Source (Settings; rung 4 of the wireless-probe feature) ---
// 0 = wired grill RTD (default). A wireless slot selects that probe's
// virtual ambient as the controlled temp. The safety chain never follows
// this setting — actuator safety and the cook log's grill column stay on
// grill_rtd_temp. Gen 2 ambient sensor is rated to 900F peak (datasheet,
// verified 2026-12-14) vs our 499F max target, so no target clamp needed.

static int s_pid_source = 0;

static void pid_source_persist(int src)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "pid_src", (uint8_t)src);
        nvs_commit(h);
        nvs_close(h);
    }
}

int grill_state_get_pid_source(void)
{
    return s_pid_source;
}

bool grill_state_set_pid_source(int src)
{
    if (src != 0 && (src < WIRELESS_SLOT_BASE || src >= NUM_MEAT_PROBES))
        return false;
    grill_state_lock();
    bool off = (s_state.mode == GRILL_MODE_OFF);
    if (off) {
        s_pid_source = src;
        s_state.pidsrc_alarm = ALARM_IDLE;   // fresh selection, fresh life
    }
    grill_state_unlock();
    if (!off) {
        ESP_LOGW(TAG, "PID source change refused — grill is running");
        return false;
    }
    pid_source_persist(src);
    char lbl[8] = "RTD";
    if (src >= WIRELESS_SLOT_BASE) grill_state_probe_label(src, lbl, sizeof(lbl));
    ESP_LOGI(TAG, "PID control source: %s", src == 0 ? "Grill RTD (wired)" : lbl);
    return true;
}

bool grill_state_pid_source_fallback(void)
{
    bool fell = false;
    grill_state_lock();
    if (s_pid_source >= WIRELESS_SLOT_BASE) {
        s_pid_source = 0;
        s_state.pidsrc_alarm = ALARM_ACTIVE;
        s_state.grill_temp = s_state.grill_rtd_temp;   // instant, not next scan
        fell = true;
    }
    grill_state_unlock();
    if (fell) {
        pid_source_persist(0);   // dropped link never silently resumes authority
        ESP_LOGE(TAG, "SAFETY: wireless PID source stale — fell back to grill RTD");
    }
    return fell;
}

static void pid_source_load_from_nvs(void)
{
    nvs_handle_t h;
    uint8_t s = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "pid_src", &s);
        nvs_close(h);
    }
    s_pid_source = (s == 0 || (s >= WIRELESS_SLOT_BASE && s < NUM_MEAT_PROBES))
                       ? (int)s : 0;
}

// --- Power-loss cook resume ---
// The actuator persists the running mode+target on every transition (and on
// mid-cook target changes); after an unexpected reboot main.c consults this
// to resume a cook in progress. A clean OFF overwrites it, so nothing stale
// survives a normal end-of-cook.

void grill_state_persist_run(grill_mode_t mode, int target)
{
    grill_state_lock();
    int64_t wall = s_state.cook_start_wall;
    grill_state_unlock();

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "run_mode", (uint8_t)mode);
    nvs_set_i32(h, "run_tgt", (int32_t)target);
    nvs_set_i64(h, "run_wall", wall);
    esp_err_t err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "persist run mode failed: %s", esp_err_to_name(err));
    }
}

bool grill_state_load_run(grill_mode_t *mode, int *target, int64_t *cook_start_wall)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t m = 0;
    int32_t t = 0;
    int64_t w = 0;
    bool ok = (nvs_get_u8(h, "run_mode", &m) == ESP_OK) &&
              (nvs_get_i32(h, "run_tgt", &t) == ESP_OK);
    nvs_get_i64(h, "run_wall", &w);   // optional (older firmware records)
    nvs_close(h);
    if (!ok || m >= GRILL_MODE_COUNT) return false;
    *mode = (grill_mode_t)m;
    *target = (int)t;
    if (cook_start_wall) *cook_start_wall = w;
    return true;
}
