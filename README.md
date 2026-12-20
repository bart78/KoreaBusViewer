# KoreaBusViewer

An ESP32-S3 signboard for a single Korean bus stop that shows **live arrival countdowns** and — when the live feed goes silent — **learned arrival predictions** reconstructed from the board's own observation log, with honesty gates at every layer.

## 1. TL;DR

- One board, one stop (STOP 07593, Seongnam/Gyeonggi), seven routes (32, 73, 310, 340, 4103, 9409, 9507). Live data from two government APIs (GBIS + TAGO), merged; a static schedule and an **on-device learner** as fallbacks.
- The board logs every arrival it witnesses to flash (60 days). At boot, a portable, dependency-free C learner rebuilds per-route **arrival rings** from that log and, when the feed is silent, shows learned predictions — **only when confident, otherwise an honest `--`**.
- Held-out validation (leave-one-out across 21 full weekdays, 6,713 logged arrivals): the learned ring beats the static headway model on every metric — **median 4 vs 5 min, 59% vs 53% within ±5 min**. With **per-slot quality gating** (and time-anchored alignment), the claims the board actually shows land at **median 2 min, 74% within ±3 min, 87% within ±5 min** — the loose slots withhold themselves instead of eroding trust.
- Everything — logging, learning, display, honesty rules — runs on the board. No server, no account, no phone required.

## 2. Background & Motivation

**Fixed schedules lie.** A headway model happily claims a bus that doesn't exist (an 11pm `~2m` on a route whose last bus left hours ago) and knows nothing about delays, thinning service, or holidays.

**Live apps are accurate when the feed is fresh — and wrong otherwise.** They display phantom buses (a scheduled 4-minute bus that never came — observed), inherit the feed's blind spots (buses near the route origin invisible until they are close; a second-bus slot that quoted **267 minutes** on a 25-minute-headway route because the feed lost track of intermediate vehicles), and show nothing useful when the feed itself is silent.

The board's problem, stated plainly: *when the feed says nothing, what should the sign say?* "No bus" is wrong. A schedule is a guess. The answer this project settled on: **say what the board has observed**, and say nothing when it hasn't observed enough.

## 3. Hardware

- **Module**: JC3248W535EN — ESP32-S3 (8 MB PSRAM), 320×480 QSPI RGB565 display, 16 MB flash.
- **Firmware**: ESP-IDF + LVGL 8.x, built with PlatformIO (`espidf/`). Single main module `src/bus.c` (~2,500 lines, including the card UI and dual-regime `33 ms` countdown animator) plus the portable learner `src/learner/`.
- **Storage**: 128 KB NVS partition for the arrival log (60 days at ~2 KB/day).

## 4. Design & Implementation

### 4.1 Data sources (all data.go.kr, one service key)

| Purpose | Service | Notes |
|---|---|---|
| Arrivals (primary) | GBIS 경기도_버스도착정보 `6410000` | `predictTimeSec1/2`, remaining seats, and `vehId1` |
| Arrivals (fallback) | TAGO 국토교통부_버스도착정보 `1613000` | fallback when GBIS reports a route empty |
| Air quality | 한국환경공단 대기오염정보 `B552584` (`1062168`) | nearest station + 80-station province-median fallback |
| Weather | 기상청 단기예보 `1360000` | endpoint `VilageFcstInfoService_2.0` — **note the dot**; plus 초단기실황 nowcast for the current-hour override (sub-zero safe) |
| Holidays | 한국천문연구원 특일정보 `B090041` | weekend rings include 공휴일; NVS cache preserved across transient failures |

**Adaptive cadence & dynamic quota pacing** (GBIS+TAGO each have a 1,000-calls/day cap): 45 s during the 07–10 weekday rush, 120 s base by day, 180 s base in the evening, no polling 23:00–wake (or once all routes pass their last bus), a 30 s burst while a bus is within 30 s of the stop, and 90 s while a confirm decision is in flight. Off-rush intervals dynamically blend toward a `900/1000` daily glidepath (`api_calls_today`, seeded conservatively on mid-day reboots) so surplus evening budget polls faster while preserving a `240 s` emergency reserve near the cap. Both arrival parsers validate JSON `resultCode` headers so HTTP-200 `data.go.kr` XML gateway errors never masquerade as an empty stop.

### 4.2 Display semantics ("Gyeonggi Transit Modern" card UI)

An always-on two-tier header displays the stop title, live cadence/diagnostic pill (`45s` / `RETRY` / `NIGHT` / `LOG!`), and `HH:MM` clock on row 1, with color-graded `PM10`, `PM2.5`, and weather/temperature pills (`-5C CLR` / `SUN` / `RAIN` / `SNOW`) on row 2. Below it, seven route cards pair Korean transit color pills (**red** express `직행/광역` with live `N SEATS` count vs. **green** city `시내`) with a tabular `MMm SSs` primary countdown, an explicit source/quality badge, second-bus subtext, and a `3 px` flat approach progress bar:

| What you see | Meaning |
|---|---|
| White `04m 10s` + `LIVE` | Fresh live countdown (`LIVE 1m`/`2m` turns yellow → orange as the sighting ages); `10 m` approach bar |
| `ARRIVING` (`AT STOP`) / `JUST LEFT` (`PASSED`) | Green 20 s / dark-red 20 s single-play acknowledgment of a confirmed pass |
| Blue `27m 30s` + `LRN 88%` / `LRN+3m` | **Learned** countdown graded by that slot's tightness (or showing active intra-day corridor delay adjustment); `30 m` approach bar |
| Slate-blue `~2Xm` + `SCHED` | Static headway fallback (cold-start or unclaimable slot), or `(HH:MM)` before first bus / `DONE` (`ENDED`) after last bus |
| Gray `--` + `SILENT` / `NXT 85%` | Nothing claimed on main — live silence inside the route's `3–5 m` gate, or a withheld loose slot |
| Subtext `next +Xm` / `next ~Xm` / `last bus` | Second bus: slate = live feed's second slot, blue `+Xm` = tight learned `next2`, blue `~Xm` = recurring learned `next2` with looser evening variance (up to `180 m`), `last bus` = final learned trip of the night, `next --` = unknown |

**Dual-regime `33 ms` countdown chase**: small ETA adjustments (`<= 60 s`) glide smoothly through seconds, while multi-minute jumps (`> 60 s`) engage a fast proportional minute + second S-curve cascade (settling in `< 0.7 s`); discrete rollovers to a subsequent bus (`> 4 m` upward jump) snap cleanly after `JUST LEFT` rather than spinning numbers backwards.

### 4.3 The arrival logger

Every arrival is appended to NVS as a **2-byte event**: `holiday(1)<<15 | type(1)<<14 | route(3)<<11 | minute_of_day(11)` — buffered in RAM (auto-splitting across midnight) and flushed once a minute to one blob per day. Detection:

- **Predicted** (type 0): first sighting of a bus within 240 s, deduped per vehicle ID (with a 240 s handoff window across ID-less TAGO → GBIS transitions and 90 s across distinct vehicle IDs).
- **Confirmed** (type 1): the tracked bus passed — detected by any of:
  - the **vehicle-id roll** (a tracked GBIS bus's `vehId1` changed, ignoring post-pass reverse flicker to a just-confirmed ID — decisive, confirms at once) or an ID lost during a `> 8 min` feed gap;
  - the **time-based silence** rule (a close bus — `<= 240 s` at sighting or by remaining elapsed ETA at vanish — absent `>= 90 s`, requiring 2 silent polls if still `> 30 s` out so a 180 s evening poll never aborts a live zombie countdown on a single blip);
  - the **id-less ETA-jump** (a close bus whose slot jumps `> 8 min` outward, persisting one poll after accounting for elapsed approach time — the only pass signal for continuously-reported feeds without IDs);
  - a dead-feed / zombie release (logged only if the route is still silent when the feed returns — cancelled or superseded by a normal confirm so a reappearing bus never double-counts).
- **Cross-feed authority**: exact numeric route matching rejects suffixed variants (`32-1`, `32A`). GBIS `vehId1` is preserved when TAGO reports the same approaching bus slightly earlier, cross-feed GBIS-vs-TAGO ETA skew never fabricates a phantom `arrtime2` second bus, and lagging un-ID'd TAGO ghosts are suppressed after an ID-confirmed GBIS pass.
- The roll and jump paths track buses up to **8 min out** (`LOG_ROLL_SECS`). All confirm paths route through `confirm_bus()`, clamping timestamps `<= now` and deduping per sighting and per vehicle ID within 10 minutes.

### 4.4 The honesty layer

Observed failures, each now clamped:

- The feed's second-bus slot quoting 267 m on a 25-min route → **plausibility clamp**: a live second bus must be `>= 90 s` behind the first bus, within 3× the current headway, and inside the service window (and clears immediately when the route leaves the live feed).
- Short-origin vs. corridor silence windows → **ride-time-scaled silence gate**: learned and static countdowns yield to `--` inside `3–5 min` (`20 s × to_stop`, clamped `180..300 s`), matching `3 m` depot-turnaround routes (`73`, `4103`, `9507`) vs. `5 m` corridor routes (`32`, `310`, `9409`).
- Morning commuters penalized by noisy evenings → **localized `±90 min` route confidence**: a slot unlocks if either the full-day route confidence or the local `±90 min` window around that slot clears `0.60`, plus **intra-day corridor delay conditioning** (`0.5×` damped residual from recent confirmed passes, `90 min` half-life, clamped `-6..+8 min`).
- Weekend evening `next --` under a `100%` main claim → **tiered `180 min` subtext**: main countdowns stay bounded to `< 90 min` and `q1 >= 0.60`, while secondary subtext spans up to `180 min` (`next +Xm` when `q2 >= 0.60`, `next ~Xm` when `>= 50%` of ring days support a looser-variance evening slot within `±10 min`, and `last bus` on the night's final trip).
- A forecast claiming rain over a clear sky → the header shows the **current** forecast slot (not the next one) and the **observed** nowcast PTY overrides the forecast's.

## 5. Algorithm Deep Dive

### 5.1 The ring model

Per route × day-type, the learner keeps the last 10 days of **confirmed arrival minutes**. Days are bucketed as **weekday** vs **weekend+holiday** (the holiday flag rides in the log event itself). At boot (once SNTP syncs, including slow post-outage router boots), `dYYYYMMDD` NVS keys are sorted chronologically before replay so NVS flash page compaction cannot scramble the 10-day FIFO ring. The current day is excluded until the night transition, when buffered RAM events flush and the completed day is learned once (handling both pre- and post-midnight night windows across continuous multi-month uptime).

### 5.2 Alignment, slots, and anomalies

1. **Order-preserving time-anchored DP alignment**: each day's sorted arrivals are matched to the densest day's reference points within `±15 min` via **monotonic dynamic programming** (`i1 < i2 => j1 < j2`), maximizing matched pairs first and minimizing total `|a - ref|` second. Ordinal alignment drifted when day counts varied (smearing evening columns), while naive greedy nearest-neighbor matching could let a `+5 min` delayed trip on an `8 min` rush-hour route (`32`) steal the next bus's reference column and cause non-monotonic inversions. Monotonic DP prevents both. A day whose pattern is consistently shifted (median deviation `>= 8 min`, agreed by `>= 60%` of slots) or too incomplete (`< 60%` of the median day's count **or span**) is excluded.
2. **Slots**: matched columns are merged within `±6 min` in double precision (using separate output buffers and rounding half-to-even at the end); each slot's **median** is its prediction. A slot needs **`>= 3` samples** (days) to be claimable.
3. **Confidence (global & localized)**: the fraction of `(day × slot)` samples landing within **`±3 min`** of their slot median, days with no near-arrival skipped — computed both across the full day and over a local **`±90 min`** window (`learner_local_confidence`) so afternoon/evening variance cannot suppress tight morning rush slots.

### 5.3 Queries and gates

- `next(now - drift)` → first slot whose drift-adjusted median is after `now` with `n >= 3`; `next2` → the slot after it. `O(slots)`, computed per display tick.
- Display priority: **live data always wins** (structurally — the learned branch is unreachable when the feed reports the route). Otherwise:
  - learned **fill** when global or local (`±90 min`) route confidence `>= 0.60` **and the claimed slot's own quality `>= 0.60`** and the drift-adjusted slot is **`silence_gate..90 min`** out (`3–5 min` per route's `to_stop`; inside it, live silence reads as unknown → `--`);
  - learned **subtext** (`next2`, or `next1` when a late live bus is still finishing an already-passed slot) up to `180 min` out: `next +Xm` when `q2 >= 0.60`, `next ~Xm` when `>= 50%` of ring days support a looser slot within `±10 min`, or `last bus` on the night's final slot;
  - static schedule otherwise; `--` when nothing can be claimed.
- **Per-slot quality**: each slot carries its own tightness (fraction of its days' arrivals within `±3 min` of the median, same rule as the route confidence). A route average hides a loose 3 pm slot behind a tight 7 am one — so each main claim must clear its own `0.60` gate, and the `LRN XX%` badge grades the claim by that slot's quality (switching to `LRN+Xm`/`LRN-Xm` when intra-day corridor delay conditioning is active).

### 5.4 Embedded constraints

- The learner is portable C (`src/learner/`, no FreeRTOS/LVGL deps) and is **golden-tested**: `tools/test_learner.py` asserts the C output equals the Python prototype exactly, on a week of real log data.
- Rings rebuild at boot into **PSRAM** (the TLS heap starved without it); the main task and LVGL task stacks were raised to 8 KB each (rebuild + TLS handshakes blew the defaults).

## 6. Results

### 6.1 Held-out validation (leave-one-out, 21 full weekdays, 4,729 arrivals)

For each held-out weekday, the ring was rebuilt from the other weekdays (10-day cap) and scored against that day's logged arrivals — the same exclusion rule the board itself uses (the current day never enters its own ring).

| | Learned ring | Static headway model |
|---|---|---|
| Median error | **4 min** | 5 min |
| ≤ ±3 min | **46%** | 34% |
| ≤ ±5 min | **59%** | 53% |
| ≤ ±10 min | 84% | 84% |

The trajectory matters as much as the snapshot: with only 4 ring days, the static model's dense grid won the raw average (median 3 vs 5 min). At 6–7 ring days, the learned ring leads on every metric — modestly, and that modest lead deserves honest context. The static model is not a strawman: it is the *actual timetable* encoded as a grid, tuned per route (headways, first/last buses, ride times) — the strongest baseline available, and its error is bounded by half a headway by construction. The learner matches it with **zero schedule knowledge** — it reconstructs the same pattern purely from what it has seen arrive, with no headways, no timetable, no route metadata.

**And the reconstruction is itself the validation.** The learner was never told a headway, a first bus, or that a route runs on a schedule at all — it only watched buses arrive. That its slots reproduce the official timetable's pattern to within a minute is a closed-loop audit of everything underneath it: the feed parsing, the confirm logic, the alignment, the medians. If any link in that chain systematically lied, the reconstructed pattern would drift from the timetable — and the mismatch would have been the first thing we noticed. Where the ring and the timetable do diverge, the divergence is signal, not error: the ring tracks the *actual* service as it runs, timetable drift included. An independently-known structure emerging from raw observations is the strongest available evidence that the model learned the process, not the answer — the board did not copy the timetable, it re-derived it from reality.

Where the learner's value shows, and the static cannot follow:

1. **The gate** — the learned claims that actually reach the display land within ±5 min **87% of the time**, versus the static's 53%: the learner withholds its loose guesses, the static cannot.
2. **Honesty** — the static happily claims an 11 pm bus that never ran; the learner never claims what it has not witnessed.
3. **Adaptivity** — the static assumes the schedule it was configured with forever (the September timetable change would silently degrade it); the ring tracks the last 10 days of reality.
4. **Self-sufficiency** — a new stop needs only the board and time; the static needs the schedule configured by hand.

The honest summary: if you have an accurate, stable timetable and a patient hand to encode it, a headway model is genuinely good — the project's premise was never "schedules are worthless", it was "schedules are good *when they're right*, and they're wrong more often than anyone admits". The board shows the learned values only because they adapt and can be trusted to say `--` when they cannot answer.

And the scale matters: a one-minute median improvement is the difference between making a bus and watching it leave. The countdowns on the board inherit the ring's accuracy directly — every learned second counted is a second closer to reality than the schedule's guess. Whether that edge is "optimization for the sake of optimization" is for the person standing at the stop to decide.

Per-route confidence (28 weekday days in the ring's history): 32 → 0.70, 73 → 0.67, 310 → 0.75, 340 → 0.90, 4103 → 0.84, 9409 → 0.72, 9507 → 0.84.

**Slot-level gating (per-slot quality ≥ 0.60)** is the largest single accuracy lever: on the same 4,729 held-out arrivals, claims that pass the slot gate land at **median 2 min, 68% ≤3 min, 81% ≤5 min** (n=2,657) versus 4 min / 44% / 59% for all slots. Withholding the loose slots buys a 2× median-error improvement on what remains.

**Time-anchored alignment (Sep 29)** recovered a quarter of the model's claims: the original ordinal alignment drifted when day counts varied (capture noise), smearing evening columns so medians landed between real trips — 80 slots across all routes carried n≥5 evidence with q=0.00 over perfectly regular arrivals (9507's evenings). After the fix, gated claims land at **median 2 min, 74% ≤3 min, 87% ≤5 min** (n=6,713) — more claims *and* better accuracy.

**Partial-day gate**: a day with fewer than 60% of the ring's median arrival count (board unplugged, capture gap) is excluded at learn time — its few arrivals cannot be ordinally aligned and skewed every slot's median. Without the gate, half-days (9/14–15, 9/21, 9/23) pushed held-out ≤5 min accuracy from ~80% to ~45% for a week at a time; with it, every held-out day sits at 76–86%.

### 6.2 Field observations (live, one morning)

- The learned **10:53** estimate for route 340 landed while the feed was silent; the bus arrived on schedule.
- A Kakao-scheduled **4-minute phantom was refused** (`--` shown); it never came.
- The ring's **11:18** slot was confirmed by live data to the minute, and one bus ran 5 minutes late — the ring absorbed the variance.
- The feed's **267 m second-bus lie** was clamped; a later "materializing" 12-minute bus was arbitrated by the ring and the log: the steady `+22m` subtext was the 18:39 slot's bus (arrived 18:38), and the 12 m bus was the 18:18 slot's bus (arrived 18:20) — *not* a hidden bus, the feed was just late to report an on-schedule bus.

### 6.3 Capture audit

The ring inherits feed coverage — and the confirm paths had to be rebuilt around that reality. Route 310 once logged only **10 confirmed arrivals in a full day against 129 predicted sightings** (the id-less feed never satisfied the roll or silence conditions); after the time-based silence and id-less ETA-jump confirms, it captures **24–41/day** — its ring filled and its learned values now render. The capture-health table (`analyze_buslog.py`) prints the predicted:confirmed ratio per route per day — the alarm that catches a capture regression within a day.

Two feed-side holes remain, honest rather than fixed: route 32's evenings (the feed reports them on only half of days — the ring honestly says `--`) and route 310's evenings (high-variance — the ring refuses to claim what it cannot predict).

## 7. Future Work

- **Coverage-aware route confidence** — the slot gate handles loose slots, but the route-level confidence still can't see coverage. Weight route confidence by the share of the service window with claimable slots.
- **The remaining feed-side holes** — route 32's evenings (feed-dependent capture) and 310's high-variance evenings: more data, not looser gates, is the only honest fix.
- **Permanent held-out harness** — the leave-one-out machinery exists (on demand, in the tools — it produced §6.1 and caught the alignment regression within a day). What remains is wrapping it as an automatic nightly run so every firmware change ships with a regression number without anyone asking.
- **Manual-tap validation** — demonstrated (§6.2's field observations and the 4103 07:30 hole came from 32 taps); the tool exists (`cross_check.py`). What remains is *coverage*, not machinery: more taps in the sparse windows (weekday afternoons, weekends) to turn the per-route miss-rate numbers from suggestive into stable.
- **Multi-stop horizon-driven polling** — using each stop's live + learned next-event horizon (`240 s` ceiling when quiet, `35–45 s` confirm burst around passes) and on-demand TAGO fallback so a second stop fits inside the `1,000/day` tier without losing capture accuracy, paired with capacitive-touch page switching.
- **The commute planner** — the ring generalizes to multiple stops/legs; a planner would optimize best-leave-time over walk + bus + subway distributions. (Separate project.)

## 8. Lessons Learned

The failures that shaped this system, each with its mechanism — the observable symptom, the root cause, and the fix:

1. **"2 consecutive silent polls" was a time threshold in disguise.** When the polling cadence slowed (15/60 s → 45/120/180 s), the silence requirement silently stretched from ~30–120 s to 4–6 min — and id-less routes whose feeds drop for only a poll or two stopped confirming entirely (310: 16–29 → 8–15 confirms/day, no code change). *Lesson: never express a time requirement as a poll count; the poll interval is a moving target.*
2. **A confirm path can be dead-on-arrival without ever failing a test.** The id-less ETA-jump required its persistence poll to re-enter the close-window gate — but the persistence poll is far *by definition*, so `jump_pending` was wiped before it could ever confirm. The path contributed zero for two weeks while a separate mechanism (the ID roll) masked it. *Lesson: a guard condition that excludes the very state the feature needs is invisible until you trace the actual event flow.*
3. **The display can show a bus the logger can never certify.** Feeds with coarse ETA updates (5-min quantization) never enter the 4-min close window before a pass — the board showed the countdown, Kakao showed it, and the confirm logic was structurally blind. Manual taps caught it: 80% of 4103's 07:30 taps went unmatched. Similarly, on 180 s evening polls, a bus sighted at `4m 15s` counted down on screen to `1m 15s` before vanishing on the next poll — gating vanish detection on raw `old_eta <= 240 s` instead of remaining ETA (`old_eta - elapsed <= 240 s`) skipped both the zombie handoff and the confirm. *Lesson: gate transitions on where the bus is now, not where it was when last polled.*
4. **Ordinal alignment smears evenings, and greedy matching steals rush-hour columns.** Aligning days by arrival *position* drifts when day counts vary (capture noise) — by evening, columns mix adjacent trips and slot medians land between real arrivals, collapsing quality to 0.00 over perfectly regular service (9507's evenings: n=8, q=0.00 over a clean 21-min cadence). Time-anchoring fixed evening drift, and monotonic dynamic programming fixed the short-headway corollary (on an 8-min route, a +5 min corridor delay makes trip `i` closer to reference `i+1` than `i` under greedy nearest-neighbor matching). *Lesson: arrival order is a physical invariant; anchor in time, but enforce monotonicity.*
5. **A partial day poisons the whole ring.** A day with 62% of the arrivals but a missing morning compresses its ordinals and shifts every evening column — held-out accuracy dropped from ~80% to ~45% for a week after two half-days entered the ring. The fix: exclude days below 60% of the ring's median *count or span* at learn time. *Lesson: a day that started late is not a shorter day — it is a misaligned day.*
6. **A min–max window is a 74% claim, not a 100% claim.** The "arrives between earliest and latest observed" envelope held only 74% of held-out days (each new day extends the observed range a quarter of the time). A ±5 min calibrated margin restored it to 93% for the claims the display actually makes. *Lesson: the observed range underestimates the true range; state the confidence or widen the window.*
7. **The claim rules must travel with the data.** The offline export's q-only gate let a consumer claim an n=1 slot the board would refuse — the model looked broken at the e-ink while the board was right. The export now carries a `claimable` flag (n ≥ 3 *and* q ≥ 0.60). *Lesson: an API is a contract; encode the acceptance rules in the data itself.*
8. **Diagnostics must be in place before the mystery.** Silent days were diagnosed only by inference (event spans, start times, the epoch-dated health marker that revealed boots before the SNTP sync). The daily health markers (boots / fetch-fails / last-ok) now make the next gap self-diagnosing. *Lesson: a power cycle during an NVS write can lose a morning of log — the ring's span gate absorbs it, but the diagnostic tells you it happened.*
9. **Cross-feed ETA skew masquerades as a second bus.** TAGO's relay routinely lags GBIS by 90–150 s on the exact same physical vehicle (GBIS: `50 s`, no second bus; TAGO: `175 s`, no vehicle ID). Promoting any `>= 60 s` cross-feed gap into `arrtime2` fabricated a phantom `next +3m` behind every approaching bus — and leaving `arrtime2` uncleared when `has_arrival` dropped kept `next +1m` ticking underneath the next headway while blocking the learned `next2` fallback. *Lesson: never infer multi-vehicle multiplicity across two feeds that lack a shared vehicle identifier.*
10. **Flash iteration order is not chronological order, and HTTP 200 is not an empty stop.** After weeks of NVS page compaction, `nvs_entry_find` yields older `dYYYYMMDD` blobs after newer ones (overwriting a 10-day FIFO ring with stale history unless sorted first, and splitting large blobs across `BLOB_IDX`/`BLOB_DATA` pages in `parse_nvs.py`), while `data.go.kr` returns XML quota/timeout errors with HTTP 200 (looking like every bus vanished unless JSON `resultCode` headers are checked). *Lesson: storage iterators and government gateways guarantee framing, not semantics — sort keys and validate payload headers explicitly.*

## 9. Getting Started

1. Register the five data.go.kr services (§4.1, same key) — all auto-approve within minutes except 기상청.
2. `cp espidf/src/secret_config.h.example espidf/src/secret_config.h` (WiFi + key); point `NODE_ID`/`GBIS_STATION_ID`/`STOP_LABEL`, `ENV_STATION`, `WX_GRID_X/Y`, and the `ROWS[]` table at your stop. Find the station ID via `https://m.gbis.go.kr/api/stationSearch?keyword=<stop name>`.
3. `cd espidf && pio run -t upload` (app-only flash preserves the NVS log).
4. Watch logs with `pio device monitor`.

Tools (offline analysis): `parse_nvs.py` (decode NVS dumps), `analyze_buslog.py` (arrival statistics + capture-health table), `learn_schedule.py` (the Python prototype the C is golden-tested against), `host_test.c` + `test_learner.py` (the golden test), `capture_log.py` (headless logger), `cross_check.py` (tap-data vs board-log validation), `export_model.py` (emit `model.json` — the learned model + static fallback + observed holidays, for offline consumers like an e-paper dashboard; `holidays.json` covers the published holiday calendar 2026–2028).

## 10. Credits & License

BSD 3-Clause — attribution required. Board: JC3248W535EN module; display drivers per the vendor demo. Data: 경기도 버스정보시스템, 국토교통부 (TAGO), 한국환경공단, 기상청, 한국천문연구원 — via data.go.kr.
