#ifndef GRILL_STATE_H
#define GRILL_STATE_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    GRILL_MODE_OFF,
    GRILL_MODE_START,
    GRILL_MODE_SMOKE,
    GRILL_MODE_SUPER_SMOKE,
    GRILL_MODE_COOK,
    GRILL_MODE_KEEP_WARM,
    GRILL_MODE_SHUTDOWN,
    GRILL_MODE_REIGNITE,
} grill_mode_t;

#define GRILL_MODE_COUNT 8

// Rolling temp history for EST calculation
// Sample every 5 minutes, keep 12 samples = 60 minutes of history
#define TEMP_HISTORY_SIZE 12
#define TEMP_HISTORY_INTERVAL_SEC 300  // 5 minutes

// Rolling graph ring (grill + target + all probes) for the LCD Graphs
// screen and GET /api/graph. Runs continuously, cooking or not.
#define GRAPH_HISTORY_SIZE 120
#define GRAPH_INTERVAL_SEC 30          // 120 x 30s = 1 hour window

typedef struct {
    bool enabled;
    float current_temp;
    float target_temp;
    char food_type[16];
    float alarm_temp;       // 0 = off, >0 = alarm threshold
    char alarm_type[16];    // "Wrap", "Beer Me", etc.
    float calibration_offset;

    // Temp history for EST rolling average
    float temp_history[TEMP_HISTORY_SIZE];
    int history_count;      // how many valid entries (0 to TEMP_HISTORY_SIZE)
    int history_index;      // next write position (circular)
    float start_temp;       // temp when probe was first enabled in this cook

    // Unified lifecycle (wired + wireless): detected -> active -> stale.
    // Wired: temp_task sets online from consecutive valid RTD reads (the
    // 0.0F fault convention stays for current_temp itself). Wireless: the
    // combustion feeder runs a patience ladder — a brief ad gap (lid, foil
    // wrap, body in the way) shows RECONNECTING with the last data held,
    // and only a sustained gap goes LOST/offline.
    bool online;            // link > 0: probe is on the roster, data shown
    uint8_t link;           // LINK_FRESH / LINK_RECON / LINK_LOST (below)
    bool seen_cook;         // was online at some point this cook (gates the
                            // lost alarm: a jack that was never plugged in
                            // must not ring)

    // Wireless-only (slots >= WIRELESS_SLOT_BASE; zero on wired slots)
    uint32_t serial;        // Combustion probe serial (binding key)
    uint8_t wnum;           // sticky W number (W1, W2, ... assigned at ack)
    int8_t rssi;            // last ad RSSI
    bool batt_low;
    float ambient_temp;     // virtual ambient (PID-source + a-col logging)
} probe_state_t;

// Slots 0-3 = wired jacks (fed by temp_task), 4-7 = wireless (fed by the
// combustion scanner). One probe model, two feeders — alarms, EST, graph,
// cookprog driver and both UIs iterate NUM_MEAT_PROBES and extend for free.
#define NUM_WIRED_PROBES    4
#define NUM_WIRELESS_PROBES 4
#define WIRELESS_SLOT_BASE  4
#define NUM_MEAT_PROBES     8

// Link-quality ladder for probe_state_t.link. Wired probes are binary
// (FRESH/LOST). Wireless get the RECON middle state: data holds on screen
// with a "reconnecting" hint, no alarm — only a sustained gap escalates.
// CSV w/a columns log FRESH data only (stale temps must not chart as live).
#define LINK_LOST   0
#define LINK_RECON  1
#define LINK_FRESH  2

// Target temp limits
#define TARGET_TEMP_MIN 100
#define TARGET_TEMP_MAX 499

// Ignite auto-disable threshold
#define IGNITE_DISABLE_TEMP 115.0f

// Shutdown burn-off length, seconds (V2 spec; Photon used 600). The
// actuator owns the behavior; the LCD and web UIs render the countdown
// from mode + shutdown_start_time.
#define SHUTDOWN_BURNOFF_SEC 900

// --- Alarm engine ---
// Alarms are evaluated by grill_state_alarms_update() (called after each
// temperature refresh) and mirrored by every interface (LCD banner, web).

typedef enum {
    ALARM_IDLE = 0,   // not armed, or armed and below threshold
    ALARM_ACTIVE,     // fired, unacknowledged
    ALARM_ACKED,      // acknowledged; re-arms when condition clears
    ALARM_DONE,       // one-shot alarms (probe action, goal): fired, acked,
                      // and spent — never re-arms until the next cook
} alarm_state_t;

// Alarm class for banner styling: goal alerts are good news
#define ALARM_CLASS_NONE  0
#define ALARM_CLASS_GREEN 1   // only goal-reached alerts active
#define ALARM_CLASS_RED   2   // any action/safety alarm active

#define ALARM_PROBE_HYST_F  5.0f   // probe re-arms this far below its alarm temp
#define GRILL_DROP_BAND_F   30.0f  // grill alarm: temp below target by this much
#define GRILL_INBAND_F      15.0f  // "at temp" band that arms drop detection
#define GRILL_DROP_DWELL_S  60     // sustained below-band time before drop fires
                                   // (lid-opens recover well inside this)

typedef struct {
    // Mode
    grill_mode_t mode;

    // Temperatures. grill_temp is what PID chases and the UIs display —
    // it follows the PID Control Source (wired RTD by default, a wireless
    // probe's virtual ambient when selected). grill_rtd_temp is ALWAYS the
    // wired grill RTD: the whole safety chain (sensor-fault shutdown,
    // igniter inhibit, flame-out, starve) and the cook log's grill column
    // run on copper no matter what PID chases.
    float grill_temp;
    float grill_rtd_temp;
    int grill_target;
    probe_state_t probes[NUM_MEAT_PROBES];

    // Actuators
    bool fan_on;
    float fan_level;        // 0..1 power fraction (V5 phase control; 1.0 =
                            // full-on, binary on non-phase builds) — lets
                            // the UIs show "FAN 62%" instead of a bare pill
    bool auger_on;
    bool igniter_on;

    // PID
    float pid_u;
    int pid_cycle;

    // Timers
    uint32_t cook_start_time;       // epoch seconds when cook started (0 = not cooking)
    uint32_t shutdown_start_time;
    uint32_t last_history_time;     // last time temp history was sampled
    // Lid-open / tending grace: monotonic second until which a deliberate
    // lid-open is assumed (set by the actuator on a fast temp drop). While
    // active, the temp-drop and starve alarms stand down and the flame-out
    // shutdown clock pauses. 0 = not tending.
    uint32_t tend_until_sec;

    // Alarms
    alarm_state_t probe_alarm[NUM_MEAT_PROBES];   // action alarms (Wrap etc.) - RED, one-shot
    alarm_state_t goal_alarm[NUM_MEAT_PROBES];    // goal reached (target_temp) - GREEN, one-shot
    alarm_state_t lost_alarm[NUM_MEAT_PROBES];    // configured probe went dark mid-cook
                                                  // (unplugged / out of range) - RED,
                                                  // re-arms on recovery; NEVER a silent vanish
    alarm_state_t grill_alarm;      // grill temp-drop alarm - RED, re-arming
    alarm_state_t sensor_alarm;     // grill RTD fault forced a shutdown - RED
    alarm_state_t pellet_alarm;     // fuel starvation suspected (auger pegged, temp diving) - RED
    alarm_state_t pidsrc_alarm;     // wireless PID source lost -> fell back to grill RTD - RED
    // Profile engine notices: gates ("WRAP NOW", RED, ack = continue) and
    // completion ("BRISKET_BOSS COMPLETE", GREEN). Text/color owned by the
    // cookprog engine; ack flows through the normal alarm ack.
    alarm_state_t prog_alarm;
    bool prog_alarm_green;
    char prog_alarm_text[48];
    bool grill_reached_band;        // grill got within GRILL_INBAND_F of target this cook

    // Cook start wall-clock (epoch seconds; 0 = unknown/not cooking).
    // Unlike cook_start_time (monotonic, for ET math) this survives
    // reboots via NVS and is for display ("Start: 7/17 11:19 AM").
    int64_t cook_start_wall;

    // Graph ring (chronology: oldest at graph_index when full, else 0)
    float graph_grill[GRAPH_HISTORY_SIZE];
    float graph_probe[NUM_MEAT_PROBES][GRAPH_HISTORY_SIZE];
    int16_t graph_target[GRAPH_HISTORY_SIZE];
    int graph_count;
    int graph_index;
    uint32_t last_graph_time;

    // Pellet hopper gauge (V5 Sharp sensor; see components/hopper)
    int hopper_pct;         // 0-100 smoothed level; -1 = no sensor / no cal
    int hopper_mv;          // smoothed sensor millivolts (cal + diagnostics)
    int hopper_alert;       // active alert tier: 0 none, 20 low, 10 critical

    // WiFi
    bool wifi_connected;
    bool wifi_ap_active;    // SoftAP setup mode ("PelletPirate-Setup") is up
    int wifi_rssi;
    char wifi_ip[16];       // dotted-quad string, empty when disconnected

    // Diagnostics
    float auger_runtime_sec;
    float igniter_runtime_sec;
    uint32_t fan_cycles;
} grill_state_t;

void grill_state_init(void);
grill_state_t *grill_state_get(void);
void grill_state_lock(void);
void grill_state_unlock(void);
const char *grill_mode_name(grill_mode_t mode);

/**
 * Per-mode targets (cook 2 finding: Smoke inherited the 250 cook target it
 * physically can't reach and rang the drop alarm all afternoon). The grill
 * has TWO remembered targets — cook (Cook/Keep Warm/etc.) and smoke
 * (Smoke + Super Smoke, default 170, NVS) — and grill_target always holds
 * the ACTIVE one, so PID, alarms, UIs and CSV need no changes. Setting the
 * mode through these functions swaps domains at the boundary; editing the
 * target while in a smoke mode edits (and persists) the smoke target.
 * A caller that needs an explicit per-step target (cookprog, resume) sets
 * grill_target AFTER the mode call — explicit always wins.
 */
void grill_state_apply_mode(grill_mode_t m);          // takes the lock
void grill_state_apply_mode_locked(grill_mode_t m);   // caller holds the lock

/**
 * Record current probe temps into rolling history.
 * Call this every TEMP_HISTORY_INTERVAL_SEC. Caller must hold the lock.
 */
void grill_state_record_history(void);

/**
 * Record grill/target/probe temps into the graph ring (self-throttled to
 * GRAPH_INTERVAL_SEC). Caller must hold the lock.
 */
void grill_state_graph_record(void);

/**
 * Mark cook start/end (mode leaving/entering OFF). Resets per-cook probe
 * baselines and ET. Caller must hold the lock.
 */
void grill_state_cook_started(void);
void grill_state_cook_ended(void);

/**
 * Save current probe configs and grill target to NVS flash.
 * Call this when the user presses Save on the probe or target screens.
 * Returns the first error hit — a partial save never reports ESP_OK.
 */
esp_err_t grill_state_save_to_nvs(void);

/**
 * Load probe configs and grill target from NVS flash.
 * Called automatically by grill_state_init(). If no saved data exists,
 * defaults are used.
 */
void grill_state_load_from_nvs(void);

/**
 * Persist / recall the running mode+target for power-loss resume.
 * The actuator writes on every mode transition and mid-cook target change;
 * main.c reads once at boot to decide whether to resume a cook.
 * load returns false if nothing was ever saved.
 */
void grill_state_persist_run(grill_mode_t mode, int target);
bool grill_state_load_run(grill_mode_t *mode, int *target, int64_t *cook_start_wall);

/**
 * Get estimated minutes remaining for a probe based on rolling average.
 * Returns -1 if not enough data, -2 if the probe is STALLED (climbing
 * slower than ~3°F/hour — a linear estimate would be absurd).
 */
int grill_state_get_est_minutes(int probe_idx);

/**
 * Soonest upcoming goal across enabled probes (minutes), or -1 if none
 * estimable. probe_idx (optional) receives which probe. Caller must hold
 * the state lock.
 */
int grill_state_next_goal_minutes(int *probe_idx);

/**
 * Which panel jack (0-4 = P1-P5) carries the GRILL RTD. Stored in NVS;
 * change only while the grill is Off — the grill channel drives PID,
 * igniter inhibit and the fault shutdown.
 */
int grill_state_get_grill_jack(void);
bool grill_state_set_grill_jack(int jack);   // false if refused (not Off)

/**
 * User-facing label for a probe slot: wired slots render as their physical
 * panel jack ("P2".."P5", derived from the grill-jack mapping), wireless as
 * their sticky W number ("W1".."Wn", "W?" before ack). Lock not required
 * (reads are tear-safe enough for labels).
 */
void grill_state_probe_label(int idx, char *buf, int len);

/**
 * PID Control Source: which sensor PID chases (separate from the grill-jack
 * setting, which is a wiring fact). 0 = wired grill RTD (default), or a
 * wireless slot (WIRELESS_SLOT_BASE..NUM_MEAT_PROBES-1) whose virtual
 * ambient becomes the controlled temp. Changeable only while Off; stored in
 * NVS. The safety chain NEVER follows this — it stays on grill_rtd_temp.
 */
int grill_state_get_pid_source(void);
bool grill_state_set_pid_source(int src);    // false if refused (not Off / bad slot)

/**
 * Wireless PID source went stale mid-cook: instantly revert PID to the
 * wired grill RTD, raise the red pidsrc alarm, and persist the fallback
 * (manual re-select while Off is required to go back — a link that dropped
 * once must not silently resume authority). Returns true if a fallback
 * actually happened (caller logs/pushes once).
 */
bool grill_state_pid_source_fallback(void);

/**
 * Get elapsed cook time in minutes.
 * Returns 0 if not cooking.
 */
int grill_state_get_elapsed_minutes(void);

/**
 * Evaluate all alarm conditions against current temps/mode.
 * Call after each temperature refresh. Takes the state lock itself.
 */
void grill_state_alarms_update(void);

/**
 * True if any alarm is ACTIVE (fired and unacknowledged).
 */
bool grill_state_alarm_active(void);

/**
 * ALARM_CLASS_RED if any action/safety alarm is active, ALARM_CLASS_GREEN
 * if only goal-reached alerts are active, else ALARM_CLASS_NONE.
 * Drives banner color on both UIs (green = good news).
 */
int grill_state_alarm_class(void);

/**
 * Write a human-readable description of the highest-priority active alarm
 * into buf. Returns false (buf untouched) if no alarm is active.
 */
bool grill_state_alarm_text(char *buf, int len);

/**
 * Acknowledge all active alarms. Each re-arms automatically once its
 * condition clears (probe cools below threshold, grill returns to band).
 */
void grill_state_alarm_ack(void);

/**
 * A changed goal is a new promise. Call after editing a probe's config
 * (caller holds the lock): goal=true re-arms the goal alarm (target
 * changed), action=true re-arms the action alarm (alarm temp/type
 * changed). Clears the one-shot DONE state so the new threshold rings —
 * cook 2's silent-200s bug: 155 wrap goals fired+acked = spent, then the
 * retarget to 200 crossed in total darkness.
 */
void grill_state_probe_alarms_rearm(int idx, bool goal, bool action);

#endif
