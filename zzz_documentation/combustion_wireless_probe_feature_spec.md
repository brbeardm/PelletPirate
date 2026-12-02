# Combustion Inc Wireless Probes — Feature Spec (V5)

**Status: PLANNED — no code yet.** Agreed in planning session 2026-12-01. Hardware
ordered: **2× Combustion Inc Predictive Thermometer (Gen 2) + WiFi Display** (no
Booster), arriving early Dec 2026. Fleet grows to 4 probes later. Implementation
begins when probes are in hand.

**Confirmed: firmware-only feature.** The probes are BLE devices; the ESP32-S3-WROOM-1
radio + antenna already on V5 handles everything. No PCB/circuit changes. ("WiFi" in
the product name lives in their Display, not the probes.)

**S3-only feature** (same policy as Pushover): BLE stack RAM does not fit the V2
WROOM-32E boards' budget. V2 boards stay wired-only.

---

## 1. Protocol summary (researched 2026-12-01 — re-verify bit layouts against the
spec repo at implementation time)

Source of truth: `github.com/combustion-inc/combustion-documentation`
(`probe_ble_specification.rst` + `meatnet_node_ble_specification.rst`). Reference
implementations for parser porting: official Swift/Kotlin libs + community Python
`combustion_ble` (bleak). **No official embedded C library exists** — we implement
against the published spec.

- **Everything we need for v1 is in BLE advertisements — no connection, no pairing
  at the BLE level.** Probe advertises every **250ms**; manufacturer-specific data,
  **vendor ID 0x09C7**, ~25 bytes:
  - 4-byte **serial number** (permanent identity — our binding key)
  - 13 bytes = **8 sensor temps, 13-bit packed**, `°C = raw × 0.05 − 20`
    (range −20..369°C, 0.05°C resolution)
  - Mode/ID byte: mode (Normal / **Instant Read** / Error), color ID, probe #1-8
    (set in their app — display hint only, never our key)
  - Battery status + **virtual sensor byte** (which sensors are core/surface/ambient)
  - Overheating-sensor flags
- **Instant Read mode**: only T1 valid. v1 ignores non-Normal-mode ads for cook
  data (no logging, no core/ambient update; registry presence only).
- **MeatNet repeating**: the WiFi Display **re-advertises every probe's data**
  (same vendor ID; payload adds product-type + network info). Scanner accepts
  direct + repeated ads, keyed by probe serial, freshest wins → free range
  extension (Display indoors bridges patio dead zones).
- **Connection-required (deferred phase)**: prediction ETA / estimated core /
  set point via GATT. Best route: one connection to the Display's UART service
  (Probe Status msg 0x45) serves all probes; avoids the probe's 3-connection
  limit (phone app typically holds one).

## 2. Architecture: one probe model, two feeders

**Extend `NUM_MEAT_PROBES` 4 → 8.** `probe_state_t` becomes the universal probe:
slots 0–3 wired (fed by `temp_task` RTD scan, unchanged), slots 4–7 wireless (fed
by the new `combustion` component). Alarms (action + goal), EST rolling average,
graph ring, cookprog driver selection, webui loops all iterate the constant and
extend automatically — no parallel subsystem, no per-feature special-casing.

`probe_state_t` additions (keep minimal):
- `source` (WIRED / WIRELESS)
- `online` flag (wireless presence; explicit — do NOT overload the 0.0°F fault
  convention)
- wireless-only: `serial` (uint32), `last_seen` (monotonic), `battery_low`,
  `ambient_temp` (for PID-driver + cook-log evaluation; core goes in
  `current_temp`)

New component `components/combustion`:
- **NimBLE** host (not Bluedroid), observer/central role, passive scan with
  duty-cycled windows (ads at 250ms → modest duty still yields ~1–2s effective
  update, comparable to the 2s RTD loop).
- Parser (0x09C7 direct + Display-repeated formats) → registry keyed by serial.
- Feeds grill_state under the existing lock, same pattern as `temp_task`.
- Temps: `current_temp` = **virtual core** (°F convert); `ambient_temp` =
  **virtual ambient**. Surface ignored in v1.
- Overheat flags surface as a warning (web banner + cooklog event), not an alarm.

RAM: +4 probes ≈ ~2.5KB state/graph growth — fine, but counts in the heap budget
(§8).

## 3. Pairing & binding — pair-from-menu (DECIDED)

No auto-bind. Explicit pairing, sticky by serial:

- Registry tracks every 0x09C7 serial heard, bound or not.
- **Settings → Wireless Probes** (LCD + web parity): list of discovered unbound
  probes ("CP-xxxxxxxx  212.4°F  batt OK  RSSI −61") → user assigns to a free
  wireless slot. Binding (serial → slot) persists in **NVS**; probe keeps its
  slot forever, across cooks and reboots, regardless of which probes show up.
- Same screen: bound-probe list with battery/signal/last-seen + **Forget** /
  reassign.
- Pairing allowed anytime (it's only a mapping); enabling for a cook follows the
  normal probe-setup flow.

## 4. Presence & staleness

- `online` = ad (direct or repeated) seen within **~30s** (tune on bench).
- Offline + bound: UI shows the slot grayed with "--".
- Offline + **enabled during an active cook**: red-class alarm + **Pushover**
  ("Wireless probe 6 lost — battery?"). Re-arms on recovery like grill alarms.
- Battery-low flag: banner + Pushover once per cook.
- Cooklog events: `WPROBE <slot> FOUND / LOST / BATT LOW` (mirrors RTD
  FAULT/OK audit pattern).

## 5. PID driver selection with wired fallback (DECIDED)

Principle: **control loop selectable, safety chain pinned to copper.**

- **Safety functions always run on the wired grill RTD** (grill-jack channel),
  regardless of PID source: flame-out detection, igniter inhibit, sensor-fault
  forced shutdown, reignite logic, pellet-starve alarm.
- New setting **PID Control Source** — separate from the existing grill-jack
  setting (that one answers "which jack carries the grill RTD" = wiring fact;
  this one answers "which sensor does PID chase" = preference):
  - Options: Grill RTD (default) + any **bound** wireless probe (dynamic list).
  - Changeable **only while Off** (same rule as grill jack today).
  - Wireless source uses the probe's **virtual ambient** sensor.
- **Auto-fallback**: wireless driver stale past timeout mid-cook → PID instantly
  reverts to the wired grill RTD, red alarm + Pushover ("PID source lost —
  fell back to Grill RTD"), cook continues. No blind-fire state exists. Manual
  re-select (while Off) required to go back to wireless — a link that dropped
  once shouldn't silently resume authority. *(open: or auto-restore after N min
  healthy?)*
- Displayed `grill_temp` follows the active PID source; log keeps both (§6).
- **Gate before enabling this rung: verify Gen 2 max ambient rating from the
  official datasheet** vs our 499°F max target — if the margin is thin, clamp
  allowed targets while a wireless source is selected. Do not guess this number.
- Expected behavior note (not a bug): ambient measured at grate level beside
  cold meat reads low early-cook → pit wall runs hotter than with the RTD wall
  sensor. Evaluate with §6 data before trusting high-stakes cooks.

## 6. Cook log: wireless ambient evaluation columns (DECIDED)

Goal: every cook produces side-by-side data to judge wireless accuracy/reliability
against the wired grill channel.

- Current header (`cooklog.c:197`):
  `time,ev,mode,grill,tgt,u,fan,aug,ign,p1,p2,p3,p4,rssi,note`
- New header — wireless columns inserted after `p4`, keeping `rssi,note` last:
  `time,ev,mode,grill,tgt,u,fan,aug,ign,p1,p2,p3,p4,w1,w2,w3,w4,a1,a2,a3,a4,rssi,note`
  - `w1..w4` = wireless slots' **core** temps — logged when enabled, like p-cols.
  - `a1..a4` = wireless slots' **ambient** temps — logged whenever the probe is
    **online**, enabled or not (the evaluation requirement: ambient rides along
    on every cook the probe attends).
  - `grill` column stays the wired grill RTD **always** (even when PID chases a
    wireless source) → direct `grill` vs `aN` comparison in every row.
- Implementation notes: bump `ROW_MAX` 160 → 256; grow the `pcols` buffer;
  per-cook analysis (mean delta, dropout count) stays offline in
  `tools/` scripts, not firmware.
- Column naming ties to **slot numbers W1–W4**, stable across cooks via sticky
  binding (§3) — so a season of CSVs tracks each physical probe.

## 7. UI

- **LCD dashboard: active probes only** (enabled, or wireless-online) — decided;
  up to 9 channels never fit the restacked V5 layout and real cooks don't use
  them all. Wireless rows get a small antenna/battery glyph. LVGL, snprintf
  (no %f).
- **Web UI (flagship)**: all bound probes with wireless badge, battery icon,
  RSSI, online state; unbound-discovered list on the settings page for pairing.
  Web-first parity; both ship in the same release.
- Menu probe navigation extends 1–4 → all 8 slots; wireless slots marked, and
  skipped when unbound.
- Probe alarm/target/food-type setup identical to wired — it IS the same
  `probe_state_t`.

## 8. Memory, coexistence, sdkconfig (the risk section)

Both risks rhyme with battles already fought on V5 — same remedy: **bench
rehearsal before integration** (§9 rung 1).

1. **Internal heap.** V5 hit S3 internal-heap exhaustion on WiFi alone
   (fixed 11-11 via `SPIRAM_TRY_ALLOCATE_WIFI_LWIP`). NimBLE controller must
   live in internal RAM (~50–80KB); host can go PSRAM
   (`CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL`). Acceptance = **measured** free
   internal heap before/after BLE init with full grill FW running, comfortable
   margin, not hope.
2. **WiFi/BLE coexistence.** Shared 2.4GHz radio, software-arbitrated
   (`CONFIG_SW_COEXIST_ENABLE`). Duty-cycled passive scan should coexist;
   acceptance = hours of scan + live web UI with zero WiFi drops and no web
   latency regression. (Same gamble class as ADC2+WiFi — which we proved on the
   bench first and won.)
3. sdkconfig churn: BT + NimBLE + coex options land in `sdkconfig.s5`.
   **Pre-req: commit the 11-11 WiFi fixes (`webui.c` + `sdkconfig.s5`) first**
   so they don't tangle into this feature's diff. Also port the 3 Pushover RAM
   fixes to `sdkconfig.s3` before any V4 build (standing item).

## 9. Build order (each rung independently testable)

1. **Bench scan rehearsal** (probes in hand, before any integration):
   NimBLE observer + parser on an S3 board with WiFi + web server live. Log both
   probes' parsed temps (all 8 sensors + virtual mapping), accept
   Display-repeated ads, record heap delta + coex stats.
   **Acceptance: zero WiFi drops over a multi-hour soak, web responsive,
   internal-heap margin measured and acceptable, parsed temps sane vs the
   Combustion app.**
2. **grill_state extension + web UI**: NUM_MEAT_PROBES→8, source/online/binding
   model, pair-from-menu on web, scanner feeds slots 4–7, staleness engine.
3. **LCD + cooklog + alerts**: dashboard active-probe rework, LCD pairing menu,
   CSV columns (§6), FOUND/LOST/BATT events, Pushover staleness/battery.
4. **PID Control Source + fallback** (§5) — only after rungs 1–3 have produced
   real-cook link-quality data (the CSVs are the safety case).
5. **Later / separate spec**: prediction ETA via GATT to the Display (msg 0x45);
   could augment or replace our EST for wireless probes. Instant-read surfacing.
   Log download. Gauge/Booster support if ever purchased.

## Open questions carried forward

- **User-facing numbering.** User's mental model: P1 grill, 2–5 wired meat,
  **6–9 wireless**. Firmware/manual/CSV currently label wired meat probes
  **1–4** (because the grill jack is selectable, meat numbering can't follow
  jack numbers). Options: (a) wireless = "Probe 5–8" (continues internal
  sequence, zero churn, breaks user's 6–9 model), (b) wireless = "W1–W4"
  (unambiguous, matches CSV w/a columns — **lean**), (c) renumber everything to
  jack-style 2–5/6–9 (matches user model, churns manual/UI/CSV). Decide at rung
  2 before labels ship.
- Auto-restore wireless PID source after link healthy N min, or manual-only
  re-select? (lean: manual-only for v1)
- Staleness timeout value (lean: 30s; tune from rung-1 bench data)
- Ambient columns during non-cook idle logging — a-cols always, or active cook
  only? (lean: whenever a log row is written anyway; zero extra rows)
- Gen 2 max ambient rating vs 499°F target ceiling — datasheet check at rung 4
  gate (never guess).
