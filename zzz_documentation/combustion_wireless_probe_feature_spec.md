# Combustion Inc Wireless Probes — Feature Spec (V5)

**Status: IN BUILD.** Spec agreed 2026-12-01. Rung 1 (bench scan) **PASSED
2026-12-12** + ~11h WiFi/BLE soak clean; web tab restructure + expanded wired
probe cards committed 2026-12-13 (`181485c`, `33a192b`). **Discovery/admission
and dynamic-roster model REVISED 2026-12-14** (§3, §4, §7) — supersedes
pair-from-menu. Hardware in hand: **2× Combustion Inc Predictive Thermometer
(Gen 2) + WiFi Display** (no Booster). Fleet grows to 4 probes later.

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

## 3. Discovery & admission — auto-enumerate + one-tap ack
*(REVISED 2026-12-14 — supersedes the original pair-from-menu/slot-assignment
design, agreed with user.)*

Core fact that shapes this section: **scanning IS the data link.** v1 is
broadcast-only (no GATT connection) — the temperatures arrive as advertisements,
so stopping the scanner means the probes go dark. There is therefore **no
discovery cutoff and no "pairing window" to time** — not at cook start, not
ever while powered. The gate is *admission to the roster*, not radio listening.

- Registry tracks every 0x09C7 probe serial heard (ghost-beacon-filtered — see
  open items; the Display's own MeatNet beacon must never reach this list).
- **Wireless admission = one-time ack.** A never-before-seen serial surfaces as
  "new probe detected" in the PROBES area (web + LCD) with live temp + RSSI;
  one tap/click activates it. This is the guard a time cutoff was going to
  provide: no neighbor's/guest's probe and no ghost beacon silently joins the
  cook display or the CSV. Cost: one tap per probe, once, ever.
- **W numbers are DENSE over the configured set** *(revised 2026-12-15 on
  bench feedback — supersedes the first-ever-seen reservation design)*:
  activation assigns the **lowest W number not used by a current binding**,
  so the first probe you add is always W1; Forget releases the label. A
  binding is sticky in NVS while it lives (W1 stays the same physical probe
  across cooks/reboots until YOU forget it — labels never reshuffle on
  their own). **Concurrent-active cap = 4** (fleet, CSV w1–w4/a1–a4
  columns, LCD grid worst case). Detected cards show the number the next
  tap will actually assign.
- **Active serials rejoin silently, anytime — including mid-cook.** Ribs at
  hour 3: wake W3 off the charger, its card appears, configure, done.
  Cooklog records the join (§4).
- **Forget**: clears the NVS binding and frees the W number; serial reverts
  to needs-ack-on-next-sight (one tap re-adds it).
- **Admission UI lives on the COOK screen** *(2026-12-15)*: a detected
  probe joins the roster grid as a teal click/tap-to-ADD card on both
  surfaces — you admit it where you're already looking. The PROBES tab is
  the cook-config view (targets/alarms/forget), not the discovery surface.
- **Wired admission = plugging in.** Physically seating a connector in your
  own board IS the consent — no ack step for wired probes.

## 4. Presence, staleness & the unified probe lifecycle
*(REVISED 2026-12-14 — now covers wired AND wireless.)*

Every meat probe, wired or wireless, moves through the same lifecycle:
**detected → active → stale/offline**. Only the admission rule differs (§3).
One model, one set of UI states, one alert policy.

- **Wired presence** comes free from the MAX31865: the driver already
  discriminates "jack empty" (D7 high-threshold fault) from a reading probe.
  Presence = consecutive valid readings on the jack. Honest caveat: "plugged
  in" is all we can sense — a probe left plugged in between cooks will show a
  card reading ambient. The contract is: **unplug it to hide it.**
- **Wireless presence** = ad (direct or Display-repeated) seen within **~30s**
  (tune from bench data).
- **Asymmetric appear/disappear timing** (the part naive implementations get
  wrong):
  - **Appear fast:** a couple of consecutive valid reads/ads → card on the
    dashboard within seconds, so the plug-it-in-then-configure-it flow feels
    immediate (configure-on-arrival).
  - **Disappear slow and loud:** an *unconfigured* probe that goes dark
    quietly leaves the dashboard after a long timeout. A *configured* probe
    (name/target/alarm set, cook active) that goes dark **grays out and raises
    a red-class alarm + Pushover ("probe lost — battery? fell out?") — it
    NEVER silently vanishes.** Re-arms on recovery like grill alarms.
- Battery-low flag (wireless): banner + Pushover once per cook.
- Cooklog events: `PROBE <id> JOINED / LOST / BATT LOW` — wired and wireless
  alike (mirrors the RTD FAULT/OK audit pattern). Mid-cook joins anchor that
  probe's start-temp/progress/graph trace at join time.

## 5. PID driver selection with wired fallback (DECIDED)

Principle: **control loop selectable, safety chain pinned to copper.**

- **Safety functions always run on the wired grill RTD** (grill-jack channel),
  regardless of PID source: flame-out detection, igniter inhibit, sensor-fault
  forced shutdown, reignite logic, pellet-starve alarm.
- New setting **PID Control Source** — separate from the existing grill-jack
  setting (that one answers "which jack carries the grill RTD" = wiring fact;
  this one answers "which sensor does PID chase" = preference):
  - Options: Grill RTD (default) + any **acked** wireless probe (§3; dynamic list).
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
- Column naming ties to **W numbers**, stable across cooks via the sticky
  serial→W# mapping (§3) — so a season of CSVs tracks each physical probe.
  (Holds 1:1 while the fleet ≤ 4 labels; revisit column mapping if the fleet
  ever grows past W4.)

## 7. UI — DESIGN LOCKED 2026-12-12, roster model REVISED 2026-12-14

**Shared model:** wireless probes are **W-numbers** everywhere (user-facing +
CSV w/a columns); wired naming is **P1 = grill, P2–P5 = wired meat jacks**.
No color chips — user's probes are both yellow; he marks them physically
(red dots). Color ID still parsed/logged, just not rendered.

**Dynamic roster (supersedes static slots):** the dashboard is a roster of
*active* probes, not a fixed grid — **no permanent "---" placeholder cards.**
- **P1 grill is always the hero** (never a card; safety chain lives here).
- Wired meat jacks **P2–P5 appear only while actively reporting** (plugged in,
  valid readings — §4) and disappear per the §4 lifecycle rules.
- **Wireless sorts first:** active cards render W-order then P-order
  (W1 W2 W3 W4 P2 P3 …). If you bought wireless probes, the ones in the meat
  outrank the spares.
- Realistic worst case today: 4 wireless + 2 wired (user typically runs
  P2/P3 + W1–W4) = exactly 6 cards = one full LCD grid, no paging.
- Configuration follows arrival: probe appears → tap its card / entry → set
  name, target, alarm. The web PROBES tab additionally allows config-ahead
  on anything it lists (§ below).

### LCD Cook Dashboard — 2×3 probe card grid (replaces 3-rows-per-probe)

- Hero compresses to ONE line: grill `current° → target°` + mode + alarm
  banner space. Temps stay top-left.
- Below: **2 columns × 3 rows of probe cards** (6 on screen), filled by
  *active* probes in roster order (wireless first — see dynamic-roster rules
  above). Card anatomy:
  ```
  ┌─ P1 Brisket ───────────┐   row 1: slot + meat
  │ 163°→203°→ET 2:40      │   row 2: current → target → ETA (h:mm)
  │ 120° Whiskey Shot      │   row 3: action alarm temp + name
  └────────────────────────┘
  ```
  Row-2 fallback if it clips: drop "ET " prefix, then thin chevrons.
  Row 3: ellipsize long alarm names; no alarm → goal state or blank.
- Wireless cards: small RSSI glyph in corner; battery icon ONLY when low;
  offline = grayed card, slot name stays visible, temps become "—".
- Alarm state renders on the card itself (border/bg in alarm-class color:
  green goal / red action) AND the hero banner.
- Overflow (>6 active): encoder rotation pages the grid. NO auto-cycling —
  the screen never moves on its own. Dormant with current hardware (4+2).
- Bottom status bar unchanged (hopper %, WiFi, clock). LVGL, snprintf (no %f).

### Web — full tab restructure (prerequisite step, before wireless cards)

Current single-scroll page is recast behind a top nav; responsive layout
that actually uses the viewport (CSS grid, cards flow: 4-5 across desktop,
2 across phone). Still one embedded HTML + existing WebSocket feed.

Top nav (frequency-ordered): **COOK | PROBES | GRAPHS | PROGRAMS | LOGS |
SETTINGS**
- COOK: grill hero + same roster model as LCD (same card mental model, same
  W/P labels, wireless-first order) — but NOT the same compression: LCD stays
  the tight 3-row telegram; web cards use their room (big temp, start→target
  progress bar, ETA + wall-clock finish, climb rate, full-word alarm line,
  sparkline, tap-to-edit target). *(Shipped for wired probes in `33a192b`.)*
- PROBES: everything, active or not — wired jacks P2–P5 with plugged/empty
  status (config-ahead allowed), acked wireless probes with battery/RSSI/
  last-seen + **Forget**, and newly discovered serials with LIVE temps
  (pinch-the-tip-to-identify) + one-tap **Activate** (§3 admission).
- GRAPHS: existing graph, full viewport, per-probe toggles.
- PROGRAMS: cook programs + profiles together.
- LOGS: cook log browser/download (promoted — it's the rung 1-4 evaluation
  workflow).
- SETTINGS: Pushover, hopper cal, WiFi, OTA/version.

**Build order:** (1) ✅ web tab restructure, zero behavior change (`181485c`);
(2) ✅ responsive COOK card grid for wired probes (`33a192b`); (3) rung 2
proper — both surfaces' wireless UI + dynamic roster + admission model in the
same release. Headroom note: post heap-fix
(LVGL pool → PSRAM via ui/linker.lf) UI work costs PSRAM/flash only
(8MB/1.2MB free), not the ~52KB internal steady-state margin.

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

1. ✅ **Bench scan rehearsal** — **PASSED 2026-12-12** (`56ff3a1`, v5.1.0):
   both probes parsed (direct + Display-repeated), temps sane vs Combustion
   app; heap crisis found+fixed (LVGL pool → PSRAM via ui/linker.lf + BLE
   trims = 85KB reclaimed, steady 52KB free); **~11h WiFi+scan soak clean**
   (heap flat 51.4/49.1KB min, dropped=0, zero WiFi drops).
2. ✅ **grill_state extension + web UI** — **CODED 2026-12-14** (`b439fea`):
   NUM_MEAT_PROBES→8, §3 admission (one-tap Activate, sticky W numbers in
   NVS + reservation on Forget, ghost filter = direct-ad-required), unified
   lifecycle + staleness engine (§4), dynamic roster on web COOK
   (wireless-first, jack-true P labels), /api/wireless + /api/pid-source.
3. ✅ **LCD + cooklog + alerts** — **CODED 2026-12-14** (`b439fea` +
   `f80fa47`, v5.2.0): card-grid dashboard w/ paging, ui_wireless admission
   screen, 8-slot set-probes tabs, 8-series graphs, CSV w/a columns +
   JOINED/LOST/BATT events, Pushover lost/battery/PID-fallback pushes.
4. ✅ **PID Control Source + fallback** (§5) — **CODED 2026-12-14**: setting
   ships defaulting to Grill RTD (web select + LCD Settings row, Off-only),
   instant copper fallback + red alarm + Pushover on stale link, manual
   re-select required; safety chain pinned to grill_rtd_temp in actuator.
   **Datasheet gate CLEARED: Gen 2 ambient peak limit = 900°F (482°C),
   continuous 750°F — vs our 499°F max target, no clamp needed.** The
   original intent stands: don't hand PID to wireless on a high-stakes cook
   until the §6 CSVs show solid link quality — the DEFAULT stays wired.
5. **Later / separate spec**: prediction ETA via GATT to the Display (msg 0x45);
   could augment or replace our EST for wireless probes. Instant-read surfacing.
   Log download. Gauge/Booster support if ever purchased.

## Open questions carried forward

- ~~User-facing numbering~~ **DECIDED 2026-12-12, refined 12-15:** wireless =
  **dense W numbers** (lowest free on activate, released on forget, sticky
  in NVS while bound, cap 4); wired = **P1 grill, P2–P5 meat jacks**.
- **CSV p-column naming vs UI labels:** CSV header has `grill,p1..p4` but UI
  meat jacks are now P2–P5 — align at the rung-3 CSV work (lean: rename CSV
  cols to `p2..p5` so a card label matches its column).
- **Display node beacon filter (rung 2, now admission-critical):** the WiFi
  Display's own MeatNet beacon shows up in the registry as a ghost "probe"
  (serial decodes as ASCII, e.g. 30303154 = "T100…", 369°F sentinel temps,
  hop≥1 — still visible raw in 12-13 bench logs). Rung 2 MUST filter non-probe
  node beacons before the §3 discovered/ack list (require product-type==probe,
  or repeated ads whose serial was also heard directly as a probe) — a ghost
  must never be offered for Activation.
- Timeout values for the §4 lifecycle: appear threshold (lean: 2 consecutive
  valid reads/ads), unconfigured-dark removal (lean: minutes, generous),
  configured-dark alarm (lean: ~30s staleness, same as wireless online flag)
  — tune on bench/first cook.
- Auto-restore wireless PID source after link healthy N min, or manual-only
  re-select? (lean: manual-only for v1)
- Staleness timeout value (lean: 30s; tune from rung-1 bench data)
- Ambient columns during non-cook idle logging — a-cols always, or active cook
  only? (lean: whenever a log row is written anyway; zero extra rows)
- Gen 2 max ambient rating vs 499°F target ceiling — datasheet check at rung 4
  gate (never guess).
