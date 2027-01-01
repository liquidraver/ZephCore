<!-- Published copy of the maintainer's working notes for this area; local bench details removed. -->
# LLD 03 — Radio Contract (LoRaRadioBase + SX126x)

> Slice 3 of the restructure program. Status: **done 2026-09-23** (Pass A + Pass B, verified; uncommitted).
> Class (HLD §9): **Platform** — replaces upstream's RadioLib wrappers (`RadioLibWrappers.cpp`, `CustomSX1262`…).
> Free to restructure; only observable behaviour that other nodes see (airtime, packetScore semantics, LBT) must be
> preserved.

## 1. Purpose and scope

The adapter that turns a Zephyr LoRa driver into a `mesh::Radio`, plus the SX126x driver patch it relies on.

| File | Lines (code) | Role |
|---|---|---|
| `adapters/radio/LoRaRadioBase.{h,cpp}` | 546 + 2374 (1221 NLOC, 62 fns) | shared state machine and algorithms |
| `adapters/radio/SX126xRadio.{h,cpp}` | 52 + 188 | SX126x hooks over `sx126x_ext.h` |
| `adapters/radio/radio_common.h` | 305 | constants, RSSI/airtime helpers, CAD tuning constants |
| `patches/zephyr/0003-lora-sx126x-native.patch` | 2015 (+1341/−84 lines, 10 files; 2026-12-28, rationale in §35, §48) | SX126x driver: async DIO1, duty cycle + retention, RX-busy latch/grace/deadline, CAD first-class, FEM LNA select, RSSI calibration tables, AGC registers 0x8B5 and 0x8A3, PA table |

Not in scope: LR11xx (slice 4), LR20xx/SX127x (slice 5) — except where they share the contract below.

## 2. Arduino mapping

Upstream: `RadioLibWrapper` (noise floor, `isReceiving`, `packetScore`, AGC reset interval) over RadioLib. Ours is a
different design on a different driver model; the behaviours other nodes can observe stay equivalent:
`getEstAirtimeFor` (exact LoRa airtime), `packetScore` (upstream formula), noise-floor semantics (EMA of idle RSSI,
reported in stats). Everything else — adaptive CAD, RX-busy gating, duty cycle, receiver hygiene — is ZephCore-only.

## 3. Interfaces

**Up (to the Dispatcher/roles):** `mesh::Radio` (Dispatcher.h, incl. the fenced ZephCore extension block) plus
`LoRaRadioBase` extras used by roles/CLI: `setRadioOverride/clearRadioOverride` (tempradio, `set radio` freeze),
`getActive*()` (CLI/UI readback), `enableRxDutyCycle`, `setRxBoost`, `setFemRxEnable`, `configSideDetectors`,
`formatCadStatus`, stats getters, `setPrefs`.

**Down (hardware hooks, subclass):** 7 core hooks every radio implements (`hwConfigure`, `hwCancelReceive`,
`hwSendAsync`, `hwGetCurrentRSSI`, `hwGetRssiBurst`, `hwIsReceiving`, `hwSetRxBoost`), CAD hooks
(`hwCadProbe/RxOutcome/RxTimeoutMs/SetPeakOffset/BasePeak/PeakMin/PeakMax`), hygiene hooks
(`hwRecalibrate`, `hwHasDriftRecal`), `hwIsChipBusy`, `hwWakeupTimeUs`.

| Hook group | SX126x | SX127x | LR1110 | LR2021 |
|---|---|---|---|---|
| core (7) | all | all | all | all |
| CAD (7) | all | none (no HW CAD) | all | all |
| drift recal | yes (§37) | — | yes | yes |
| `hwIsChipBusy` | yes | — | — | — |

**Driver extension API:** `sx126x_ext.h` (from `patches/zephyr-new`) — 17 functions (RSSI inst/burst, `is_receiving`,
RX boost, FEM LNA, CAD probe/outcome/timeout, detPeak offset/base/min/max, duty-cycle restarts…).
Included from the driver-private directory via `CMakeLists.txt` (`zephyr/drivers/lora/native/sx126x`).

## 4. Execution context

- Mesh thread: everything in the public API, maintenance (`triggerNoiseFloorCalibrate`, `cadMaintenance`,
  `radioMaintenance`), `startSendRaw`.
- Driver DIO1 work queue → `rxCallbackStatic` (writes the SPSC ring, bumps counters, calls the RX notify callback that
  posts `MESH_EVENT_LORA_RX`).
- `lora_tx_wait` thread (per adapter, 2 KB): waits on the TX poll signal with a budget of
  `max(TX_TIMEOUT_MS, 2 x airtime + 1 s)`, publishes the completion latch, restarts RX. Priority above the main thread (§47).
- Shared state across contexts: atomics (`_in_recv_mode`, `_tx_active`, `_tx_complete`, ring head/tail, counters);
  `_last_rssi/_last_snr` are word-aligned volatiles.

## 5. State machines

TX: `startSendRaw` (final `isReceiving` gate → `_tx_active` → configureTx → async send; LBT in-driver) → wait thread →
latch → `isSendComplete()` consumes it. RX: `startReceive` (continuous or duty-cycled, sized from primary-source
constraints) → DIO1 → ring. CAD: probe scheduling → probe (CAD_ONLY + explicit RX) → verdict → per-level stats →
safety step / staircase (knee-seeking) → offset → `hwCadSetPeakOffset`. Receiver hygiene: temperature drift (confirmed twice) → recalibration
(LR families only).

## 6. Data owned

RX ring 8 × 262 B ≈ 2.1 KB; TX buffer 256 B; CAD stats `CAD_NUM_LEVELS` × 8 B; noise-floor and hygiene state < 100 B;
TX wait thread stack 2 KB.

## 7. Configuration

Kconfig (8): `ZEPHCORE_MAX_LORA_TX_POWER`, `ZEPHCORE_LORA_LOG_LEVEL`, `ZEPHCORE_NOISE_FLOOR_INTERVAL_MS`,
`ZEPHCORE_LORA_RX_DUTY_CYCLE`, `ZEPHCORE_LORA_DC_MIN_SYMBOLS`, `ZEPHCORE_SX126X_HELTEC_REG_PATCH`, …; prefs (5 fields
read): `freq`, `bw`, `sf`, `cr`, `tx_power_dbm` (plus CAD prefs pushed through `setCadParams`).

## 8. Dependencies

Out: Zephyr LoRa API (0.9.0), `sx126x_ext.h` / `lr11xx_lora.h` / `lr20xx_lora.h`, `helpers/NodePrefs.h` (L2 data
type), `helpers/LoRaConfig.h` (defaults). In: all four `main_*.cpp`, roles (via `getRadioDriver()` casts for CLI/stats).

## 9. Invariants

1. RX 24/7; the radio is never PM-suspended (HLD R6.4).
2. `hwIsReceiving()` clears sticky reception bits only to release an expired preamble grace or a blown payload deadline
   (corrected in slice 4: the earlier "never clears" wording was wrong for all three drivers); the RX-busy latch is
   bounded by that deadline.
3. `isSendComplete()` is one-shot; completion is published before `isTxActive()` drops.
4. The CAD offset moves only on the mesh thread and persists only through `onCadOffsetChanged()`; during a temporary
   override the staircase is suspended and only the starvation relax may step the *visitor's* offset.
5. Duty-cycle windows honour `deaf ≤ (P − 2D − 1)·Tsym` and `2R + S ≥ (P + 14)·Tsym`; RX gain and TX modulation
   registers stay in the retention list (set once at init).
6. No AGC reset on any family (§36); drift recal on every family but the SX127x (§37).

## 10. Known debt

- **`LoRaRadioBase` is five things in one class** (1221 NLOC): TX/RX core (310), config/override (120), noise-floor
  sampler + estimator (115, one 266-line function), adaptive CAD controller (280), receiver hygiene (137), plus
  stats/formatting (176). The CAD controller and the floor estimator are pure algorithms buried in a hardware class,
  so neither is unit-testable — `cadLevelMinEff()` still carries a comment about a sign bug that made it inert.
- **Two sources of radio defaults, and they disagree.** ~20 reads are `_prefs ? _prefs->x : LoRaConfig::X`, but the
  radio never runs without prefs (companion constructs with them; repeater/room `setPrefs()` before `begin()`), so the
  fallback is unreachable. Meanwhile `NodePrefs.h` hard-codes the defaults again as literals "MUST match LoRaConfig.h",
  and they don't: `LoRaConfig::BANDWIDTH = 62` (uint16) vs `prefs->bw = 62.5f`.
- **TX-wait thread boilerplate repeated in each adapter** (own `K_THREAD_STACK_DEFINE` + `startTxThread` in `begin()`),
  though only one radio ever exists.
- **Dead:** `reconfigureWithParams()` (never linked in any build, Phase 0).
- **Comment volume:** ~50% of `LoRaRadioBase.cpp` is comments, much of it measurement history and incident narrative.
- **Driver-private include path** for the extension headers (`CMakeLists.txt` reaches into
  `zephyr/drivers/lora/native/sx126x`).
- ~~LR1110 lacks `hwCadPeakMin/Max`~~ — **wrong in Pass A** (corrected in Pass B): `LR1110Radio` implements both,
  and the LR11xx driver's floor of 40 is documented as deliberately binding at SF6/7 below BW125.

## 11. Simplification candidates

Arduino impact is **none** for all (platform class).

| ID | Candidate | Evidence | Effort | Risk | Behaviour | Decision |
|---|---|---|---|---|---|---|
| S3-01 | **Extract `CadController`**: stats, level bounds, re-anchor, probe-level picking, knee-seeking staircase, safety step, starvation relax, decay — a pure class over a 5-call hardware interface (`basePeak/peakMin/peakMax/setPeakOffset`, probe verdicts fed in). `LoRaRadioBase` keeps probe execution and scheduling. **Add host unit tests** (`tests/unit/cad_tests.cpp`) pinning today's behaviour: knee seek, plateau hold, safety step (pathological / over-cap), starvation relax during override, re-anchor across a base change, clamp windows. | `LoRaRadioBase.cpp:1609-2350` | M-L | M | identical (tests + bench `cad.stats`) | |
| S3-02 | **Extract `NoiseFloorEstimator`** (seed, warm-up, periodic unguarded bypass, outlier gate, EMA step, clamp) and the median-of-N helper; unit tests. The sampler scheduling/guards stay in `LoRaRadioBase`. | `LoRaRadioBase.cpp:1023-1289` | S-M | L | identical | |
| S3-03 | **One source of radio defaults:** prefs mandatory (assert in `begin()`), delete the ~20 unreachable `LoRaConfig` fallbacks; `NodePrefs.h` initialises from `LoRaConfig` instead of literals; `LoRaConfig::BANDWIDTH` becomes 62.5 (float). | §10 | S | L | none on air (fallback unreachable; prefs values unchanged) | |
| S3-04 | **TX-wait thread owned by the base** (one static stack, started in `LoRaRadioBase::begin()`), removing the per-adapter stack + call. | 4 adapters | S | L | identical | |
| S3-05 | Remove dead `reconfigureWithParams()`. | Phase 0 | S | L | none | |
| S3-06 | **Comment diet** as in S2-10: incident history and measurements move to this LLD's design notes; ≤ 3-line rationale stays in code. | ~1150 comment lines | M | L | none | |
| S3-07 | **Public include path for driver extension APIs** (`include/zephyr/drivers/lora/sx126x_ext.h` etc.), dropping CMake's reach into driver-private directories. Touches patch 0003 (one-owner rule: regenerate carefully, keep its preamble). | slice-1 note | S-M | M | none | |

**Suggested order:** S3-05 → S3-03 → S3-04 → S3-02 → S3-01 (largest; tests written first against the current code,
then the extraction must keep them green) → S3-06 → S3-07 (optional).

**Verification:** 10 role builds; unit tests (new) for the extracted algorithms, run against the code *before*
extraction first; bench: `get cad.stats` evolving and the offset behaving as before on the Wio (SX1262) and T1000-E
(LR1110), plus the DM/ACK regression.

## 12. Pass B log (2026-09-23)

Decisions: S3-01..S3-07 all approved (S3-06/07 as optional extras). Baseline: a local tree (10 role builds of the
slice-2 tree).

| ID | What was done | Notes |
|---|---|---|
| S3-05 | `reconfigureWithParams()` removed. | **Phase 0 was wrong: it was not dead.** The observer's `set freq/sf/bw/cr` called it 4x. It ignored its arguments and called `reconfigure()`, so those call sites now call `reconfigure()` directly. Behaviour identical. |
| S3-03 | Adapters take no prefs pointer. The one binding path is `setPrefs()` before `begin()`, and `begin()` logs an error and refuses to start without it. All `_prefs ? … : LoRaConfig::` fallbacks are gone. The companion's `temp_prefs` copy and the observer's `s_radio_prefs` placeholder are gone: every role now binds its live prefs before `begin()`. `LoRaConfig` is now in prefs units (`FREQ_MHZ` 869.618f, `BANDWIDTH_KHZ` 62.5f; the unused `PREAMBLE_LEN` is dropped) and is the one source that seeds `initNodePrefs()` and `RepeaterDataStore`'s invalid-prefs fallback. The stale "radio uses compile-time LoRaConfig defaults" notes in RepeaterMesh/RoomServerMesh are removed. | **One behaviour change:** `LoRaConfig::TX_POWER_DBM` follows `CONFIG_ZEPHCORE_DEFAULT_TX_POWER_DBM`, so a repeater/room/observer whose prefs file fails validation now falls back to the board's default power instead of a flat 22 dBm. That matters on external-PA boards (W12 5 dBm, Station G2 6 dBm, Heltec V4 12 dBm…). The runtime cap `CONFIG_ZEPHCORE_MAX_TX_POWER_DBM` already applied. Fresh devices are unchanged. The companion's radio now reads its prefs through one pointer from `Radio::begin()` onwards instead of a copy taken ~60 lines earlier, and nothing modifies the radio fields in between. |
| S3-04 | `LoRaRadioBase` owns the one TX-wait stack (`lora_tx_wait_stack`) and starts the thread in `begin()`. `SX127x/LR1110/LR2021Radio::begin()` are deleted; `SX126xRadio::begin()` remained only for the Heltec 0x8B5 patch (since gone: the patch moved into the driver, §23). | Thread still starts before the device-ready check, as before. |
| S3-02 | `adapters/radio/NoiseFloorEstimator.h` (header-only): `sortAndMedian()`, seed/warm-up/periodic-bypass/outlier gate/round-to-nearest EMA/clamp, `isQuiet()`. The sampler (cadence, guards, burst, burst-quality counters, AGC evidence) stays in `LoRaRadioBase`. | Arithmetic moved statement for statement (`int` floor, the same truncating median). |
| S3-01 | `adapters/radio/CadController.{h,cpp}`: per-level stats, the level window (driver clamp), re-anchor, visits (`beginVisit/endVisit` replace `_cad_temp_offset` + `cadEffectiveOffset()`), probe-level picking, the pending CAD_RX verdict, safety rung, knee staircase, starvation relax. The hardware side is the 4-call `CadHw` interface (`hwCadBasePeak/PeakMin/PeakMax/SetPeakOffset`), which `LoRaRadioBase` implements privately. `LoRaRadioBase` keeps probe scheduling and execution (`cadMaintenance`), the decay timer, the maintenance deadline and `formatCadStatus`. Tuning constants moved to the Zephyr-free `radio_tuning.h` so both classes build on the host. | Dead state removed: `_cad_last_probe_ms` (written, never read) and a comment describing a retry member that no longer existed. |
| S3-06 | Comment diet: `LoRaRadioBase.cpp` 2374 → 1465 lines and `.h` 546 → 378 (together with the S3-01/02 moves). About 60 comments were cut to ≤ 3-line rationale; the history and measurements are in §13. The dead `const bool lbt = true; if (!lbt)` placeholder and a dangling comment for a removed chip-temperature hook are deleted. Stale references to the old CAD method names are fixed in `CommonCLI.cpp`, `lr11xx_lora.c` and `docs/ARCHITECTURE.md`. | Proven comment-only: the post-diet images are byte-identical to the pre-diet ones (see Verification). |
| S3-07 | `sx126x_ext.h`, `lr11xx_lora.h` and `lr20xx_lora.h` move to `patches/zephyr-new/include/zephyr/drivers/lora/`, so they are copied into Zephyr's public include tree. Adapters and drivers include `<zephyr/drivers/lora/…>`. The three CMake `target_include_directories(${ZEPHYR_DIR}/drivers/lora/…)` reaches are gone. Patch 0003 changes by one `#include` line plus one preamble sentence; its preamble is otherwise untouched. | The old copies in the Zephyr tree are removed by `zephyr_new_files.cmake`'s stale-copy sweep (they are untracked there). All three were pure API headers (`device.h` + stdint only). |
| tests | `tests/unit/radio_tests.cpp`: UNIT-NOISE-001..004 and UNIT-CAD-001..008 (seed/clamp, warm-up and bypass gate, rounding and dead zone, median; clamp window, re-anchor, knee up/down/hold/not-warm, busy-cap hysteresis, safety pathological/over-cap/cap-0/rail, visit + starvation relax, sweep and neighbour mix, pending tp/fp/withdraw/reset/saturation decay). | "Tests first, against the current code" was not possible as planned: `LoRaRadioBase` needs Zephyr and cannot build on the host. So the move is statement for statement (reviewable in the diff), and the tests pin the behaviour the old comments and `docs/ADAPTIVE_CAD.md` describe. |

**Host test suite (`tests/`, gitignored, run in CI on Linux):** it had been broken by slice 2 and nobody noticed.
The fixture named `mesh::StaticPoolPacketManager`, `helper_tests.cpp` included the deleted `mesh/RTC.h`, and the
logging stub lacked `LOG_MODULE_DECLARE`. All three are fixed. Run it through WSL
(`python3 tests/run.py run --profile quick --sanitize`); on Windows/MinGW the weak `battery_curve_default` does not
link. Three cases fail, and they failed identically on the pre-slice-2 sources (`2e2d852`), so they are **not
regressions**: UNIT-DISPATCH-002, UNIT-DISPATCH-016 and UNIT-SYNC-013. They are recorded for a separate look.

**Verification (2026-09-23).**
- *Builds.* 10 role builds are OK before (a local tree) and after (`post3a`), and there are no new warnings. The four
  radio families also build individually (wio SX1262, t1000_e LR1110, meshtracker_x1 LR2021, ttgo_lora32 SX127x).
  Sizes: companion RAM −320 B (the `temp_prefs` copy is gone); flash is within ±32 B on every role.
- *Comment diet.* `post3b` (after S3-06) is **byte-identical** to `post3a` on all 10 images.
- *Host tests.* 82 PASS / 3 FAIL, the three being the pre-existing failures above; all 12 new radio cases pass.
- *Bench, slice-3 build on the Wio (SX1262) and T1000-E (LR1110).* Prefs load (radio params and TX power intact).
  DM/ACK regression on the bench channel: 12/12, new↔new and new↔old (XIAO on 1.17.4). Live mesh through the
  rooftop repeater: 6/6. After 10 min, `get cad.stats` on the Wio reads 7/13/6 probes across −1/0/+1, and on the
  T1000-E 10/20/10 with 3 and 1 false positives booked through the deferred CAD_RX verdict. That is the same 1:2:1
  mix and bookkeeping as the slice-2 build before the flash. Settings are restored.

## 13. Design notes (moved out of code comments, S3-06)

The code keeps a short rationale; the history and measurements behind it live here.

**TX wait budget.** `max(TX_TIMEOUT_MS, 2 x airtime + 1 s)`. A flat 5 s is shorter than many legal packets (255 B:
28.6 s at SF12/BW62.5, 10.2 s at SF9/BW31.25), so the wait expired mid-transmission and `startReceive()` pulled the
radio out of a working TX. Keeping `max()` leaves every fast preset exactly as it was. The doubling is capped before
the addition so the budget cannot wrap on its way into `K_MSEC()`.

**TX verdicts.** A driver that raises the TX signal with a negative result (the SX126x chip Tx timeout, `-ETIMEDOUT`)
used to be counted as sent. The SX126x path is latent while an RX callback is registered, and it is the reason the
LR11xx/LR20xx timeout handlers do not raise the signal. The completion is latched *before* the RX re-arm, because
`onAfterTransmit()` + `startReceive()` is a full SPI reconfigure, and a dispatcher pass landing inside it used to
abandon a transmit that had in fact finished. The `_tx_active` CAS in `startSendRaw()` is what makes the early
publish safe: the dispatcher may collect the completion and come straight back while the wait thread is still
re-arming RX, and a plain set would clear `_tx_active` under the new transmit.

**`isSendComplete()` owns `_packets_sent`**, as upstream's `RadioLibWrapper::isSendComplete()` does `n_sent++`, so
the radio's total and the dispatcher's flood/direct tallies move on the same call. As independent counters on
independent threads they disagreed by thousands.

**Light-sleep block across TX.** With nothing else runnable during a transmit, an ESP32 repeater slept through it and
met TX_DONE as a wake event rather than an interrupt, so the completion landed late or not at all (the EXT1 note in
the sx126x HAL). The PA dominates the current while keyed, so the lock costs nothing measurable.

**LBT entry.** `startSendRaw()` no longer cancels RX before sending. `_in_recv_mode` stays 1, so the driver's
`send_async` takes its RX->TX entry CAS; on CAD-busy it restores RX itself, and the C++ failure-path
`startReceive()` then hits the driver's idempotent fast path. This saves a 1-3 ms cancel/restart round trip.
`isReceiving()` reads false during the CAD window because `_tx_active` is already set. S3-06 removed a
`const bool lbt = true; if (!lbt)` placeholder; there is no Kconfig for it and it compiled to nothing.

**Duty-cycle window sizing** (SX1261/2 DS rev 2.2 §13.1.7, AN1200.36).
- *Catch.* The worst case is a preamble starting D−ε symbols before a window closes, so it must complete in the next
  window: sleep + wake transition ≤ (P − 2D − 1)·Tsym, with one symbol of margin for the RC64k timer. This is
  stricter than AN1200.36's own P ≥ sleep + D, which ignores the arrival at a window's tail.
- *Complete.* DS: "Tpreamble + Theader ≤ 2·rxPeriod + sleepPeriod". An early detect restarts the timer with 2R + S,
  which must cover the rest of the preamble + sync (4.25) + header (~8), rounded to P + 14 symbols. The driver also
  sets StopTimerOnPreamble; this sizing keeps packets safe under either documented timer behaviour.
- *Floor.* R ≥ (D + 1)·Tsym, so any single window can detect on its own.
- D = 8 is Semtech's sniff-mode figure (AN1200.36 §4); their time-synced LoRaWAN stacks budget 6. SF5/6 need 12
  (RadioLib/LBM).
- The budget is derated by `CONFIG_ZEPHCORE_LORA_DC_MARGIN_PCT`, because the RC sleep timer drifts several % over
  temperature and the wake transition is a "may vary" figure. An overshoot drops phase-edge packets regardless of
  signal strength.

**Airtime.** Uses the *active* params, so a `tempradio` node estimates for the preset it is transmitting on. Upstream
asks the radio (`getTimeOnAir()`); these accessors are our equivalent. SF5/6 on SX126x/LR11xx/LR20xx carry two extra
sync symbols and 8 more header bits (Semtech `lr11xx_radio_get_lora_time_on_air_numerator`). Treating SF5 as SF6
charged 397 ms for a 126 B SF5/BW62.5 CR4/8 packet whose true airtime is 237 ms, confirmed by TX timing. LDRO
follows `zc_lora_ldro()` (Tsym > 16.38 ms, §21), the rule every driver uses; the old `sf >= 11` was right only at
BW125.

**Noise-floor sampler.**
- *Cadence.* It owns its deadline; the 5 s housekeeping timer that used to pin it is gone. A blocked attempt
  retries after `NOISE_FLOOR_RETRY_MS`, at most `NOISE_FLOOR_MAX_RETRIES` times, so a persistently busy radio cannot
  make the retry period the wake period.
- *`d` counter.* `dc_blocked` exists because the r/b/a counters only move inside a started burst, and a whole line
  of reasoning was once built on the wrong counter.
- *Settling.* GetRssiInst needs time after RX entry (DS Table 13-82): ~0.25 ms at BW62.5, against an RX window
  orders of magnitude longer.
- *Burst independence.* Measured on air 2026-07-29 at BW62.5: 84-90% of bursts return N identical values, and the
  rest average ~6 dB of spread. The reads are independent (the degenerate share falls and the spread rises when
  ambient comes up). The burst is ~300 µs against a ~200 ms packet, so a neighbour's packet is either wholly inside
  or wholly outside it. The median therefore rejects sub-300 µs glitches and bad SPI reads, **not** interference:
  that is the job of `isReceiving()` and the estimator's outlier gate. An old comment credited the median with
  "rejecting up to N/2−1 outliers". Reads are spaced by the RSSI averaging window, which matters only at narrow
  presets.
- *Abandoned bursts.* A burst abandoned for a preamble/header is not a read fault. It also keeps a calibration CAD
  off the air on the LR families, whose own `isReceiving()` re-check cannot see it: the sampler's re-arm has just
  zeroed the latch.
- *Reading `sp:`.* A high zero-spread share alone is not a fault, because a steady channel reads identically at
  integer-dB resolution. A high share with mean 0.0 means N copies of one sample from inside a single averaging
  window. Measured: 0.6/90% quiet, 0.9/84% with the floor at −103.
- *One wake per interval.* The CAD probe used to take its own single RSSI read on its own deadline: two 15 s grids
  ~3 s apart, one extra wake per interval forever, on every repeater. It now rides on this sample.

**Noise-floor estimator.** Warm-up W = 8 ticks accepts everything, so a bad seed cannot lock the real floor out
behind a tight threshold. Since 2026-11-09 the warm-up weighs its samples equally (step 1/2, 1/3 .. 1/8, a running
mean): with the fixed 1/8 step a seed 8 dB low still left ~2.7 dB after warm-up (the roof's -112 seed took four
minutes to reach -104); now ~1 dB. A sample below `noise_floor_min_dbm()` is rejected rather than clamped to it:
that function's premise is that no channel reading can lie there, and the chip's empty code (-127 at BW >= 62.5)
used to be folded in at -126, about -3 dB per occurrence.

**Confirmation read (2026-11-09).** GetRssiInst returns -127 and then ramps for several ms after an RX entry
(measured, §17), and most RX entries are invisible to the sampler: duty-cycle wakes, the driver's re-arm after
every packet, the re-arm after a CAD busy. Rather than predict them, the sampler distrusts the readings they
produce: a seed, or a median `NOISE_FLOOR_CONFIRM_DB` (6) or more below the floor, is read again after
`NOISE_FLOOR_CONFIRM_DELAY_MS` (10, past the ~8 ms ramp) with the same guards, and the second median is used.
A genuinely quieter channel confirms itself; a dip does not. Cost: one 10 ms sleep of the mesh thread on such
ticks only (RX completion runs on the driver's work queue). Counted as `c` in `get cad.stats`; readings still below
the thermal minimum after that are dropped and counted as `l`, and the tick is retried like a refused burst. The CAD
probe uses the confirmed value. The threshold is narrow-band-safe: at BW <= 41.7 kHz the
thermal minimum is below -127, so an empty-code read there is caught only by the confirmation. After warm-up, samples ≥ floor + 14 dB are rejected, except every 16th tick, so new
interference or an antenna change is still tracked; the EMA's 1/8 weight damps isolated spikes. The step rounds to
nearest with a sign-aware half: plain `>>` biases down (−1>>3 = −1, +1>>3 = 0), and plain `/` has a ±7 dead zone.
The resulting dead zone is ±3 dB (unit-tested). The lower clamp tracks bandwidth (thermal noise is 10·log10(BW);
BW31.25 sits ~3 dB below BW62.5), because a fixed rail pinned narrow presets high and never engaged on wide ones.

**Adaptive CAD** (also `docs/ADAPTIVE_CAD.md`).
- *Level window.* The window is narrowed to the driver's clamp: on the LR2021 at SF7 the base is 51 and the clamp
  is 48, so offsets −3..−8 all programmed one peak and the staircase random-walked into the floor on sampling noise.
  `levelMinEff()` was once inert because of a sign error (`base - CAD_LEVEL_MIN`). The per-family clamps (SX126x
  12-48, LR11xx 40-100, LR20xx 48-90) are firmware guardrails, not chip limits.
- *Base tables.* Per-SF **and** per-BW, from Semtech's LoRa Basics Modem v4.9.0 (`ral_{sx126x,lr11xx}.c`) and the
  LR2021 DS Table 6-19. The flat "SX126x SF+13 / LR 56-68" figure has been obsolete since 2026-08-29.
- *Re-anchor.* The offset is persisted but the stats are not, so a base-table change in a firmware update kept the
  offset and silently moved the peak. The peak is what was measured (base 51 / −7 → base 44 / 0); `stored_base = 0`
  means unknown and changes nothing.
- *Visits.* The base detPeak is per-SF/per-BW (SF7→SF12 is 5 counts on SX126x, 16 on LR11xx), so a `tempradio`
  visit starts at the visited preset's base. A freeze (`set radio` / `set freq` + reboot) keeps the running offset.
  The configured offset never moves during a visit, which keeps visitor values out of prefs, because
  `Dispatcher::maintenanceLoop()` persists any change in `getCadOffset()`.
- *Probe levels.* With auto off, parking outside the sweep window used to get no probes at all: 49 min at −8 gave
  0 probes, which made the safety rung a no-op exactly where it exists. So the probe goes where the operator is
  parked.
- *Staircase.* The FP-vs-detPeak curve falls with rising detPeak and flattens past a knee. The controller seeks the
  knee from three rungs' slopes (≥ 50‰ per level is steep), so the result does not depend on a site's FP floor. It
  descends only on a flat plateau that is already clean (≤ 50‰), which stops a flat but noisy curve walking to the
  sensitive rail.
- *Busy cap.* The cap applies to the *total* busy rate: on a congested hilltop most busies are real distant traffic
  the node would capture anyway. Descent hysteresis is 40% of the cap. It used to be a flat 100‰: right at cap 25,
  zero at cap 10 (the recommended hilltop value), which turned the staircase into a one-way ratchet.
- *Safety rung.* Not gated on `cad.auto`, because `auto off`, `busycap 0` and a not-yet-warm level are exactly what
  a hand-tuning operator sets. The pathological path (≥ 90% busy over ≥ 20 probes) ignores the cap: a cap of 0 is a
  policy about a working detector, not permission to sit mute. It is the proactive half of the pair; the starvation
  relax needs an own transmit, which on a silent mesh may be 47 h away.
- *Starvation relax.* Ignores auto, the cap and the stats (120 warm probes are half an hour away, and the harm is
  observed directly). It moves one step at a time, and runs during a visit on the visitor's offset.
- *CAD_RX ground truth.* It replaced a four-poll confirmation that confirmed ~1/4 of busies on the best node and
  1/45 on a duty-cycled LR1110. The deadline is taken *after* the blocking probe: taken before it, it was short by
  the whole CAD (~131 ms at SF11, ~262 ms at SF12), every false positive was discarded, and FP read ~0 everywhere.
  No CAD_RX ground truth means no probing, which today applies only to the SX127x (no hardware CAD). The LR2021 was
  once excluded because its chip CAD_RX exit is bounded by cad_timeout (24 bits of 32 MHz = 524 ms, against a 1704 ms
  max packet at SF7/BW62.5). Since `355ce04` (2026-09-02) every family runs CAD_ONLY and arms its own SetRx in RTC
  steps (512 s), so the LR2021 is probed too (not hardware-verified at the time; corrected in slice 5).

**Receiver hygiene.**
- *Stuck AGC (removed 2026-12-21, §36; kept here for the measurements).* Semtech's remedy (warm sleep + recalibration) is not in the datasheets. A periodic reset fires most
  on busy channels, where a received packet has just proved the AGC works. Arduino's `agc_reset_interval` shipped
  defaulted to 0. The reset is not free: it fires at the *end* of a silence, which is when traffic resumes, and a
  packet was lost 92 ms after the re-arm (T1000-E, 2026-08-23). So silence is a prerequisite and a frozen floor
  reading the corroboration. The noise floor is not reset; the old periodic reset (removed in fe6e585) zeroed it on
  every fire, and that is what made it a net loss.
- *Drift recal.* Image calibration is valid within ±10 °C / 10 MHz, and the LR2021 also advises PLL/AAF beyond
  ±20 °C. The LR2021's temperature compensation covers only TX-induced crystal drift and refuses to run with a TCXO.
- *Board temperature.* The MCU die sensor is used, not the radio's junction: reading the radio during its
  duty-cycle sleep wedged the LR1110 BUSY-high 7 times in 47 min (12-18 s deaf each, one packet lost, 2026-08-23),
  and the junction sensor also sees PA self-heating.
- *Timing.* The recal confirms on a second reading (it also waited 60 s after a TX until 2026-12-21, §37). Temperature is
  read hourly; at 15 s that was 240 chip commands an hour.
- *Family gating (AGC reset, removed: §36).* Only the SX126x has the jammed-AGC fault (Semtech's remedy and Arduino's `agc_reset_interval` are
  both SX126x-era; neither the LR11xx UM nor the LR2021 DS describes one). On a T1000-E (2026-08-23), the 60 s after
  an AGC reset carried a 7.4% packet-miss rate against 0.6% elsewhere, and one deaf stretch began at one reset and
  ended at the next.
- *Sampler diagnostics.* On a duty-cycled LR1110 the sampler once completed ~0.2% of its attempts (5 bursts in 9 h,
  against 1007 on an SX1262 beside it). That led to the read counters and then `dc_blocked`: without the latter, a
  sampler refused outright and one running perfectly both print b0/a0.

## 14. Design notes (moved out of code comments, whole tree, 2026-10-06)

### `adapters/radio/LoRaRadio.cpp`

**Direction-only fast path.** When a reconfigure changes nothing but the TX/RX direction, the full `hwConfigure()` ->
`lora_config()` call is skipped. The driver already holds a valid configuration for the target direction from an
earlier cycle (RadioSetRxConfig / RadioSetTxConfig with TxTimeout 4000), and `Radio.Rx(0)` / `Radio.Send()` use those
register values directly. That avoids the modem_acquire -> modem_release -> `Radio.Sleep()` round trip, about 5 ms on
every TX/RX transition. Since 2026-12-14 it covers the SX127x too: the LoRa Basics Modem backend keeps one modem
config for both directions. The loramac-node backend it replaced was excluded, because there `Radio.SetTxConfig()`
and `Radio.SetRxConfig()` configured disjoint internal state (TxTimeout included), so skipping either on a direction
change left that state uninitialised (LLD 05 §23).

### `adapters/radio/radio_common.h`

**RSSI read timing (SX1261/2 DS rev 2.2, Table 13-82).** A median of N reads rejects outliers only if the N reads are
independent. The chip updates RSSI once per averaging window; reads issued faster return the same sample, and the
median degenerates into one read with extra SPI traffic. The published table is indexed by GFSK channel-filter
bandwidth. Across all 19 rows the product window_us x BW_kHz lies in 921..938, so `936 / BW_kHz`
(`RSSI_WINDOW_BW_PRODUCT`) reproduces every published value to within a microsecond. The separate "RSSI delay" column
(BUSY falling edge to first valid sample) is 12 to 15 times the window over the same rows. Caveat: Semtech documents
this for GFSK only and publishes no LoRa equivalent. The RSSI path is the same analog/AGC chain, so the figures are
used as the best available proxy, not as specified LoRa values; `get cad` reports the measured burst spread so the
assumption stays falsifiable on hardware.

**Burst statistics are halved at 8192 (`RSSI_BURST_STATS_CAP`).** The three counters behind the `sp` field of
`get cad` are halved together when the burst count reaches the cap, which preserves the mean and the zero-spread
share exactly. The hard constraint is the display: a remote CLI reply is capped at `CLI_REMOTE_REPLY_SIZE` (161 B)
and has to hold the header plus three level lines, so no field may grow without bound. At one burst per 15 s a free
counter passes 500 000 in three months; 8192 keeps it to four digits. The second reason: halving turns the totals
into an exponential forgetting window, so they describe recent conditions and are not anchored to the channel at
boot. The same idea as `CAD_STATS_DECAY_PROBES`, which halves the CAD counters every 1440 probes (§44).

**Noise-floor retry is 5000 ms (`NOISE_FLOOR_RETRY_MS`).** A due sample that lands while the radio is mid-packet,
transmitting or in its duty-cycle sleep window is retried on this deadline instead of waiting a full interval. The
value reproduces the old retry grid exactly: before the deadline conversion a blocked sample waited for the next 5 s
housekeeping tick. It matters under RX duty cycle, where the chip sleeps much of the time and blocked attempts are
the norm: a shorter retry there can push the wake rate above the fixed tick the conversion replaced.

**Wide bandwidths are accepted under both spellings** (the round name people type and the chip's true value from a
data sheet, e.g. 200 and 203); both select the same modem setting. Only the LR2021 implements them. Every other
driver here falls back to 125 kHz for an unmapped enum, which would be a silent mismatch, and that is why the CLI
accepts a bandwidth above 500 only on an LR2021 build (the range check in `CommonCLI.cpp`).

**`noise_floor_min_dbm()` is thermal noise with no noise figure.** kTB at 290 K: -174 dBm/Hz + 10*log10(BW_Hz). A
passive receiver cannot read below it, so it is the one place a sanity clamp belongs: anything under the line is a bad
RSSI read, not a quiet site. Adding a receiver noise figure would clamp above what the hardware can legitimately
report and manufacture a floor, which is what the old fixed -120 rail did to BW 62.5 kHz: -120 is that preset's
kTB + NF, so the floor was pinned on every EMA update. Bandwidth is the only term that moves; SF changes the SNR the
demodulator can decode at, not the noise power in the channel, so it must not appear. For reference, a typical SX126x
(NF about 6 dB) reads about 6 dB above these values: BW 62.5 kHz measures about -120 dBm on a quiet site against a
-126 dBm kTB limit.

## 15. Received header without payload CRC (2026-10-30)

In LoRa explicit-header mode the header carries a payload-CRC flag, and the chip checks the payload CRC only when that
flag is set. A header whose flag reads off (a misread header that still passed its own 5-bit header checksum, or noise
decoded as a frame) therefore hands an unchecked payload to the host as a good packet. Before this change every
ZephCore driver delivered such frames. MeshCore and ZephCore always transmit with CRC on, so a received frame without it
is never valid traffic: each driver now treats it as a CRC error when the modem is configured with CRC on
(`docs/ARCHITECTURE.md` §5.2.3 lists the per-chip flag). RadioLib's `SX127x::readData()` already rejects these
("most likely damaged packet header"); upstream MeshCore PR #3739 (open, 2026-10-30) adds the same for its other
wrappers.

**Evidence.** A debug build on repeater A (RAK3401 1 W, SX1262) tagged every reception whose header said no
CRC or a coding rate other than the configured one, without dropping it. Over about 48 000 receptions
(2026-10-29 06:20 to 2026-10-30 22:00 UTC, 5th-percentile SNR -6 dB) exactly one was tagged: 2026-10-30 09:17:50,
SNR -15, header CRC off and CR 4/6 (the mesh uses 4/5), a 1-observer frame of random bytes decoded as a direct request.
Noise delivered as a packet; a flood-type frame like it would be repeated mesh-wide. The register reading was
validated on the bench: with the XIAO S3 configured for CR 4/8, `0x0749` reported the received 4/5, so the header
registers hold the received header and not the local configuration.

**Hardware test (SX1262).** A XIAO S3 built with `packet_crc_disable = true` sent channel messages next to repeater A.
On the tag-only build repeater A tagged 10 of 10 direct receptions as header CRC off; vanilla neighbours that heard the
same frames with bit errors repeated them mesh-wide with 5 to 56 of 83 bytes wrong. With this change repeater A logged 8 of the
10 as rejected, each within a second of its send (2026-10-31 07:24-07:29 UTC; the dropped frames' MAC verified); the other 2
overlapped traffic repeater A was receiving or forwarding. None of the 10 messages reached any observer, because repeater A was the XIAO's only clean link into the mesh.

**Natural traffic (SX1262).** In the 15 hours after that test (2026-10-31 07:30-22:30 UTC) repeater A rejected 12 frames on
its own, about one an hour. The tag-only build showed far fewer because it could only report frames that went on to parse
as packets. All 12 were damage or noise:
- 10 carried an undefined payload version (2 or 3), and 1 had a path longer than the frame, so
  `Dispatcher::tryParsePacket()` would have discarded those 11 anyway.
- 10 had a header coding rate other than the configured 4/5 (0 and 7 are not valid at all).
- 1 began with 25 bytes of the LoRa whitening sequence: the modem decoded constant symbols, not data.

Eleven matched no packet on the regional mesh map within 3 minutes. The twelfth was a flood response
received with about 10 bytes wrong and 4 extra, which repeater A also received intact 5 times within the same 7 seconds.
Its header parsed, so before this change repeater A would have repeated it as a damaged copy. No rejected frame was a
packet repeater A did not also receive intact.

**What it does not fix.** The damaged copies seen on the regional mesh map (1-2 bits flipped in the last payload bytes, or a
length off by whole path hops) are not explained by this: in 89 of 89 traceable cases the repeater that emitted the
changed copy had logged receiving the intact original, and the no-CRC frames repeater A rejects are almost all
unparseable (11 of 12 above), not copies with a flipped tail. Their cause is still open; this change only closes the
unchecked-payload path.

**Cost.** One register read (SX126x, SX127x) or one command (LR11xx `GetLoRaRxHeaderInfos`, LR20xx packet status) per
received LoRa frame, after RX done.

## 16. LBT slot, outcome counters, and what an 8-symbol CAD would cost (2026-11-09)

**Slot.** `LoRaRadio::getLbtSlotMs()` is the dispatcher's backoff resolution (LLD 02 §18): `LBT_CAD_SYMBOLS` (4, the
same constant `buildModemConfig()` now sets as `cad.symbol_num`) times the symbol time of the active SF/BW, plus
`LBT_TURNAROUND_US` (3 ms: the host's CAD-done → SetTx step, which ADR 0006 puts at about 1-3 ms on SX126x, and the
PA ramp), rounded up. 12 ms at SF7/62.5 kHz, 135 ms at SF12/125 kHz. LR2021's hardware CAD→TX is faster than that;
the larger figure only makes slots coarser, never too fine.

**Counters.** `startSendRaw()` counts each attempt once: `_lbt_gate` (refused before the driver: not ready,
`isReceiving()`, previous TX still ending), `_lbt_busy` (`-EBUSY`), `_lbt_err` (any other driver error),
`_lbt_clear` (TX started). On a busy verdict it stores a deadline (now + max-packet airtime + 100 ms) in
`_lbt_busy_until`; `rxCallbackStatic()` takes it with a CAS on the next reception, good or CRC error, and counts
`_lbt_busy_rx` if it was still in time. Plain `uint32_t` for the mesh-thread counters, atomics for the two the RX
callback touches. A CAD that fails inside an LR11xx/LR20xx driver and then transmits anyway is counted as `clr`: the
driver does not report it. SX127x has no CAD, so `formatLbtCounters()` prints `lbt:none` there. Output and reading
guide: `docs/CLI_commands.md`, `get lbt.stats`.

**8-symbol LBT CAD: can it cost us a packet?** Only in one way: during the CAD the chip is not receiving, so a packet
whose preamble starts during the CAD must still have enough preamble left once RX is back. The CAD sees that preamble
and reads busy, and the driver restores RX (about 1-3 ms). Semtech wants 8 preamble symbols for a guaranteed detect
(AN1200.36, the same figure as `CONFIG_ZEPHCORE_LORA_DC_MIN_SYMBOLS`). In the worst case, a preamble starting as the
CAD starts, what is left is preamble − CAD symbols − the CAD processing tail (32/BW, a fraction of a symbol) − the restart (up to 3 ms):

| Preset | Preamble | 4-symbol CAD leaves | 8-symbol CAD leaves |
|---|---|---|---|
| SF7/62.5 kHz (Tsym 2.05 ms) | 32 | ~26 | ~22 |
| SF8/62.5 kHz (Tsym 4.1 ms) | 32 | ~27 | ~23 |
| SF9/62.5 kHz (Tsym 8.2 ms) | 16 | ~11.5 | **~7.5** |
| SF10-12 | 16 | ~11.5 | **~7.5** |

So at SF7/SF8 an 8-symbol CAD cannot make us miss a packet; at SF9 and above (16-symbol preamble, `preambleLengthForSF()`)
it can, by about half a symbol, and stays at 4 there. A packet already in its payload when the CAD starts is lost to us
either way, since its preamble was missed. When the CAD reads clear we transmit, and our own packet costs far more
receive time than the CAD. The calibration probes run the same CAD length, so they would grow from 8 to 16 ms per probe
at SF7 (0.1% of a 15 s probe interval).

**What an 8-symbol CAD would take.** The base detPeak drops with the symbol count (`sx126x_cad_detect_peak()`: -1 at 4
symbols, -2 at 8; the LR families have their own tables), and `setCadParams()` re-anchors a stored offset to keep the
*absolute* detPeak, which at 8 symbols is a different sensitivity. So it needs a symbol count per SF (8 at SF ≤ 8, 4
above), the `/4s` in `formatCadStatus()` made dynamic, a `cad.reset` on upgrade, and a bench comparison on SX1262,
LR1110 and LR2021 using `get lbt.stats` (`busy` share and `rx`) and `get cad.stats` (false-positive rate) before and
after. Not done yet. (Correction, 2026-11-10: on SX126x the "4-symbol" CAD ran 16 symbols until build
20261110f; §20 has the fix and the 4/8/16 trial.)

## 17. LBT diagnostic lines (`lbt_logging.conf`, 2026-11-09)

Why: `get lbt.stats` on the roof repeater showed 63-65% of attempts busy and a 27 s refusal streak, and counters
cannot say whether a streak was traffic, interference or a broken CAD. The lines record every attempt so a streak can
be laid against the RX lines and the noise around it.

**Path.** `Dispatcher::noteTxAttempt()` (compiled only with `CONFIG_ZEPHCORE_LBT_LOGGING`) calls the role hook
`logTxAttempt()`; the repeater and room server print through `packet_log_lbt()` in `helpers/PacketLog.h`, on the mesh
thread, after `zc_console_line_start()`, exactly like the packet lines, so nothing splits them. For a driver outcome
the text comes from `LoRaRadio::formatLastTxAttempt()`, which `startSendRaw()` fills on every return path.

**Format.** `LBT t=<uptime ms> <outcome> ref=<LBT refusals before this attempt> retry=<backoff ms, 0 = none>
[len=<raw> type=<payload type> route=<F|D> q=<ms since first queued> d=<delay queued with>] nf=<noise-floor estimate>
qn=<packets queued> qa=<oldest queued ms> free=<free pool slots> pfail=<empty-pool allocations>` (the queue fields
2026-11-20, LLD 02 §28).
The packet fields are absent when nothing was dequeued yet. `q` and `d` (2026-11-10) give the per-hop delay: on a
`clr` line `q` is the whole time from queueing (for a forward, the reception that triggered it) to the TX start, `d`
the forward delay drawn then (one LBT slot draw since 2026-11-10, LLD 02 §21), and `q - d` the time held by LBT, the duty budget and other queued packets.
`Dispatcher::stampQueued()` sets both at the two first-queue sites (`processRecvPacket()`, `sendPacket()`), in two
`Packet` fields that exist only in LBT-logging builds (8 bytes per pool packet); LBT and budget re-queues keep them.
Outcomes:

| Outcome | Where | Meaning |
|---|---|---|
| `clr` | `startSendRaw()` ok | CAD clear, transmit started (`nocad` on SX127x: sent unchecked) |
| `busy rssi=<6 dBm values>` | `-EBUSY` | CAD busy; SX126x only: GetRssiInst at about 0.25, 1, 2, 4, 8 and 16 ms after the driver restored RX. `-128`: chip BUSY (duty-cycle sleep). LR families print plain `busy`. SX126x also prints `pre=<P\|-><H\|-><E\|-> fp=<ms\|->` (§19): preamble / header / header error latched in RX just before the CAD, and ms since the last preamble that gave no header |
| `err=<errno>` | other driver error | e.g. a CAD that timed out (SX126x) |
| `gate=ready\|rx\|tx` | refused before the driver | chip BUSY, `isReceiving()`, previous TX still ending |
| `toolong` | | packet larger than the TX buffer |
| `hold-rx`, `hold-ready` | busy gate | deferred while receiving / chip not ready; `retry` is the wait |
| `final` | final gate | re-queued just before `startSendRaw()` |
| `recover` | RX-busy, nothing ended for 10 s | `recoverRxState()` ran; the next line is the attempt that follows |
| `rx-end` | busy gate | a reception ended while a deferral waited for it; `retry` is the backoff from now (LLD 02 §19) |
| `rxend ok len= air= rssi= snr=`, `rxend err` | RX callback | a reception ended (decoded / CRC or header error), uptime of the callback; printed by the mesh thread on its next `recvRaw()` |
| `fpre n=` | busy gate (SX126x) | `t` is when the RX-busy gate first saw a preamble that then gave no header within the grace (foreign sync word or failed sync); `n` such preambles since the last line, only the latest time kept. Printed with the `rxend` lines (§19) |
| `txfail`, `txfail-drop` | `loop()`, transmit accepted but not sent | first failure: the packet is queued again, the next line for it is the retry / second failure: dropped (§38, 2026-12-22). No `U: TX` line belongs to that attempt |
| `relax`, `relax-max` | 60 s starvation | CAD relaxed one step / already at its least sensitive step |

Lines start with `LBT ` and contain neither `U: ` nor `-> `, so mctomqtt neither takes them for packet lines (its
`PACKET_PATTERN.match()` is anchored) nor for a CLI reply (it searches for `-> ` in what arrives during a command).

**Reading them.** Packet lines carry the node's RTC time to the second, LBT lines the uptime in ms; the upload adds
the Pi's UTC second, and the file keeps serial order, which is exact. A busy followed by an `RX` line within one
max-packet airtime is the same evidence `get lbt.stats` counts as `rx`. The `busy` RSSI separates a strong foreign
carrier (high RSSI, no RX lines) from LoRa traffic. `nf` is the slow, quiet-moment estimate, so it will not show a
short carrier; the busy RSSI does.

**Cost.** One `printk` per attempt and hold-back (a few hundred per hour on the roof), plus one RSSI read per busy
verdict. Normal builds compile none of it. Version string gains `+lbtlog` (LLD 01 §16).

**Transport (local tooling, local tooling, not in git).** As for repeater B: mctomqtt at
`log_level = "DEBUG"` writes every serial line to its journal; `diagpush.py` reads the journal, keeps lines matching
`DIAG_KEEP` (default now `TXC|RXC|LBT t=|U: TX,|U: RX,|U RAW:`), drops back-to-back repeats (mctomqtt may log a line
twice with different prefixes) and uploads each minute to `diagsink.py` on a private collector. Lines arriving while
mctomqtt runs a command (0.5-1 s, three `stats-*` commands every 300 s) are consumed by its `read_all()` and lost to
both mctomqtt and the log: about 0.5%.

**Busy RSSI series (2026-11-09).** The first roof upload had `rssi=-127` on all 29 busy lines, and so did a build
that waited the GetRssiInst settle time (`rssi_settle_delay_us()`, 240 µs at 62.5 kHz) before its single read. -127 is
the chip's raw value (byte 0xFE/0xFF), not a code of ours; the cause is still open. Suspects: the RX duty-cycle state the
driver re-enters inside `send_async` on CAD busy, or a longer start-up than the settle time. The busy verdict now takes
six reads, the first after the settle time, the rest after `k_usleep()` gaps (about 0.25, 1, 2, 4, 8, 16 ms), so one
roof run shows when the values become real. Effect on reception: none on SX126x. A read is a plain SPI command
that leaves RX running; the driver returns -128 without touching SPI while the chip is BUSY, so duty-cycle sleep is not
woken. RX completion runs on the driver's own work queue, so the mesh thread's up to 16 ms pause only delays processing
the packets queued in that time. The LR families are excluded: there each read restarts RX (see `hwGetRssiBurst()`),
which could drop the packet that made CAD busy; the old single read had that defect too.

First result (roof, 8 busy verdicts, 2026-11-09): every series reads `-127,-127` at 0.25 and 1 ms, then climbs and
levels by 8-16 ms, e.g. `-127,-127,-92,-85,-79,-80` and `-127,-127,-110,-102,-99,-99`. So after the driver re-enters
RX, GetRssiInst returns the floor code for more than 1 ms and then ramps like an averaging filter starting from the
bottom; only the 8 and 16 ms values are readings of the channel. They lie 0-20 dB above the noise-floor estimate
(-102), i.e. the busy verdicts were real LoRa signals, some at or below the floor (LoRa decodes below noise). 

**Does the ramp reach the noise floor? (checked 2026-11-09).** Exposure: the sampler waits only
`rssi_settle_delay_us()` after a host-stamped RX entry and cannot see duty-cycle wakes. On the roof (SF7/62.5 kHz,
P = 32, D = 8, 5% margin, TCXO 5 ms) the duty cycle is ~35.8 ms RX, ~22.7 ms sleep, ~6.5 ms wake, and reads only get
through while BUSY is low, i.e. in the RX window. If every wake began like the busy series (>1 ms of -127, levelled by
~8 ms), about 3-6% of bursts would read -127 and ~15-20% would read low. The estimator only rejects samples *above* the
floor; a low one is always folded in, and a -127 is clamped to `noise_floor_min_dbm()` (-126 at 62.5 kHz) rather than
discarded, although that function's own comment calls such a reading a bad read. One such sample moves the floor
about -3 dB (EMA 1/8). Evidence: the `nf=` field of 831 LBT lines over ~40 min (three boots) shows no -3 step; floor
moves were ±1 dB except one -2, +2, +3, +4. So the full -127 phase is at most rare after duty-cycle wakes; the ramp
seen in the busy series may be specific to the host's SetRxDutyCycle from STDBY after CAD. One boot seeded at -112 and
climbed to -104 over four minutes, consistent with a low first sample during warm-up. Done the same day without
waiting: sub-`floor_min` readings are discarded, low readings and seeds are read twice, and the warm-up is a running
mean (§13, "Confirmation read").

## 18. Adaptive CAD review on the roof (2026-11-09)

Question: does the staircase tune detPeak toward the real knee, or drift deaf? Two structural biases, from the code:
(1) the CAD_RX verdict books every real-but-undecodable signal as FP (mid-payload detection after a missed preamble,
sub-sensitivity traffic, other sync words), which pushes the staircase up; (2) `cad.busycap` (default 15%) raises
detPeak until fewer than 15% of quiet-moment probes trip, deliberately trading faint real traffic for airtime, which
conflicts with "never transmit over traffic" (ADR 0006 layer 4). `docs/ADAPTIVE_CAD.md` still described the pre-CAD_RX
verification (RSSI rise in a 12-symbol window) and called the upward bias "the safe direction"; corrected.

Roof data before the d-build reflash (uptime 75 min, stats RAM-only): `a:on o:-1 pk:19(b20/4s)
sp:0.5/83%(137 r1098/b1/a1/d87) bc:15%`; rungs -2 `30p 13b 8f 5t`, -1 `63p 1b 1f 0t`, 0 `32p 2b 0f 2t`; probe
interval 20 s. So neither bias is acting here: the node sits one step below base, at a knee (1.6% vs 43% busy), the
cap far from binding. Context from the same read: `get lbt.stats` 66% busy, 82% of busy verdicts followed by an RX;
`stats-packets` recv 1707, recv_errors 556 (25% of frames arrive corrupt: a flood storm of one type-2 packet in many
copies was running). Every reflash resets the probe stats, so a step decision (120 probes per rung) needs about a
day undisturbed. Candidate changes: count a PREAMBLE_DETECTED/sync after a CAD_RX busy as real (done the same day, below);
reconsider the busy cap's default for repeaters (bias 2, open).

**Preamble-backed outcome (2026-11-09).** Each driver keeps `cad_rx_signal`, cleared when the probe's Rx is armed and
set by `*_cad_rx_note()` on every IRQ status read (DIO1 work handler, the RX-busy poll, the SX126x parked-RX watchdog)
that shows PREAMBLE_DETECTED, HEADER_VALID or HEADER_ERR while the probe is armed. On the probe's timeout the driver
resolves PREAMBLE instead of TMOUT when it is set; `*_cad_rx_outcome()` returns 3 and `CadController::resolvePending`
books it in `LevelStats::pre` (`u` in `get cad.stats`), which neither `fpRate()` nor the staircase counts as an FP.
SX126x only noticed RX_DONE/CRC_ERR before, so a header error counted as FP there; LR11xx/LR20xx already counted header
errors as packets and keep doing so. PREAMBLE_DETECTED is not routed to DIO1 on any family; it stays latched until the
next status read, which the timeout's own handler pass performs, so the bit cannot be missed by a quiet interval. Its
noise firing (`dc.restarts` ~150/h on the roof, about 3% per 400 ms window) is the price: such an FP is now booked as
`u`. Watch `u` against `f` on the roof before reading the staircase's next moves.

Also from the d-build's 26 min on the roof: `c7/l0` over 26 noise bursts, i.e. 27% of floor samples read 6 dB or
more low and were re-read. The RSSI dip after an unseen RX entry is common, not rare as the `nf=` trace suggested
(§17): the old estimator folded about a quarter of its samples in low, offset by the EMA's ±3 dB dead zone and the
other samples.

## 19. Undecoded busy energy and RX duty cycle on the roof (2026-11-10)

**Finding (build h, overnight 2026-11-09 21:34 to 11-10 05:19 UTC).** The gaps between decoded packets looked
usable: inside holds over 5 s, 76% were 20 ms or longer (LLD 02 §20). The retries found otherwise. Outcome after
`rx-end`, by drawn wait:

| Drawn wait | `clr` | `busy` | `hold-rx` |
|---|---|---|---|
| 12 ms | 15% | 58% | 25% |
| 24-36 ms | 11% | 51% | 37% |
| 48-120 ms | 8% | 32% | 59% |

Of 4711 busy readings, 36% had a decoded packet on air or starting within 60 ms. 18% had none, but an RX error ended
within 600 ms. 45% had neither: energy repeater A never decoded and never reported as an error. Its last busy-RSSI read
had a median of -93 dBm (p10 -101, p90 -82), against a floor of -101. Runs of such readings (716 with at least 2
readings) spanned a median 248 ms, p90 676 ms, max 2.4 s, about one packet's airtime. So a shorter LBT window would
not open these gaps.

**Hypothesis.** repeater A ran with RX duty cycle on (`get rxduty` 1; the Kconfig default is off, so it was set at
runtime). The sniff timing assumes a 32-symbol sender preamble. A sender with a shorter preamble, or one whose preamble
falls in a sleep window, is never synced to: CAD sees the whole packet as energy, and the receiver neither decodes it
nor reports an error. If that is so, repeater A also misses and does not repeat those packets. The alternative is
foreign LoRa traffic on 869.618 MHz (another sync word, so no header).

**Test.** `set rxduty off` and a reboot at 2026-11-10 06:10 UTC, on build `...20261110a` (no per-copy delay, LLD 02
§20). Before the switch, the same build with duty cycle on ran 40 min: `lbt.stats` clr 84, busy 479 (85%), rx 241,
max 11.2 s. Compare the undecoded-busy share, decoded receptions/min, RX errors, the win rate and waits. A drop in
undecoded energy and a rise in receptions point to duty cycle; no change points to foreign traffic.

**Result (06:12-08:09 UTC, 117 min, duty cycle off): no change; the hypothesis is rejected.**

| Run | Decoded/min | RX error share | Busy share | Undecoded busy | Wait median / p90 / max | Win |
|---|---|---|---|---|---|---|
| Duty on, build h, overnight (476 min) | 15.1 | 22% | 84% | 45% | 1.97 / 4.6 / 21.7 s | 13.8% |
| Duty on, build a (38 min) | 15.9 | 22% | 85% | 43% | 2.2 / 5.2 / 11.1 s | 13.1% |
| Duty off, build a (117 min) | 20.1 | 23% | 82% | 47% | 2.0 / 4.9 / 21.3 s | 14.1% |

The higher reception rate is the morning's traffic (busy and win shares did not move). The RX error share and the
undecoded-busy share stayed where they were, so the sniff mode does not lose these packets' starts. repeater A stays
with duty cycle off (the Kconfig default). The diagsink query is capped at 8 MB; two days of LBT lines exceed it,
so pull per hour (`q="2026-11-10 07:"`).

**Logging added (2026-11-10, after the duty-cycle test).** CAD cannot tell MeshCore from other LoRa traffic at
SF7/62.5 kHz: the sync word (0x12) passes once, after the preamble, and a 4-symbol CAD never sees it. The receiver
can tell, at a packet's start: HEADER_VALID needs our sync word. `sx126x_is_receiving()` already holds TX for a
preamble only for the grace ((preamble + 8) symbols, ~82 ms at SF7/62.5), then treats it as foreign. It does not
block TX after that; only the pre-TX CAD does. The driver now records that release: first-seen time and a count
(`sx126x_lbt_rx_evidence()`). It also records the status latched in RX just before each pre-TX CAD: one
GetIrqStatus, about 10 µs before an 8 ms CAD, in every build. The busy line shows both (`pre=`, `fp=`), and each
release gets an `fpre` line. The release is seen only while the dispatcher polls the gate, that is while something
is queued, which is when a busy reading happens. A preamble whose header failed (weak, overlapped) looks the same
as a foreign one. A packet whose preamble the receiver missed leaves no evidence at all.
How to read it: a busy with no decoded packet near, but `fp` under one packet airtime, is a candidate foreign or
failed-sync packet. A busy with `fp=-` or an old `fp`, and nothing decoded near, is a packet whose start went
unseen. A rule that lets TX through foreign traffic would need that split to be clean (it is not built).
Flashed to repeater A as `...20261110b` at 08:11 UTC (duty cycle still off); `lbt.stats` before the flash, since
06:12: clr 310, busy 1460 (82%), rx 761, max 9.9 s. The fields reach diagsink.

**Result (08:12-09:15 UTC, 63 min, 640 busy readings with the new fields).** Header-less preambles do occur:
3.1/min released by `sx126x_is_receiving()` (a lower bound, since the release is seen only while something is
queued), in bursts (gap p10 270 ms, median 6 s). 27% of them have an RX error within -200..+800 ms, so part are
MeshCore packets whose header failed, not foreign ones. None started inside a packet repeater A decoded. They do not
explain the undecoded busy energy. Busy readings split by what else was seen:

| Busy reading | n | `pre=` latched | `fp` < 600 ms | `fp` >= 600 ms | Last RSSI median |
|---|---|---|---|---|---|
| Decoded packet on air or starting | 222 | 96% none, 4% `E` | 35% | 65% | -90 dBm |
| RX error ends within 600 ms | 110 | 94% none, 5% `E` | 51% | 49% | -94 dBm |
| Neither (undecoded) | 308 | 95% none, 5% `E` | 41% | 59% | -93 dBm |

The undecoded readings look like the ones caused by decoded MeshCore packets: the same small share of latched
header errors and almost the same share of recent header-less preambles, which is the background rate during holds.
No `fp` was under 100 ms, because the grace holds TX that long. 59% of the undecoded readings had no header-less
preamble in the last 600 ms (longer than any packet's airtime here), so the receiver never saw that packet start.
None followed repeater A's own TX. All busy readings, and the `clr`s too, come 50-600 ms after a reception ends,
because every retry is timed from one, so timing does not split them either.

The likeliest source is a packet that starts while the receiver is locked onto another: the SX126x does not look
for a second preamble during a reception, so a flood copy that overlaps the one being received leaves only energy
after it ends (the 58% busy at the first 12 ms slot, §19 table above). That is MeshCore traffic, and TX must wait for
it. **A foreign-traffic exception is not worth building:** at most a few per cent of busy readings carry evidence of
a foreign start, and that evidence also fits a failed MeshCore header. The logging stays in `lbt_logging.conf` builds.

**Where the wait comes from (06:00-09:15 UTC, packet log).** repeater A decoded 594 distinct packets in 3538
receptions: 6.0 copies of each (flood REQ 8.0, PATH and ANON_REQ 6.9, GRP_TXT 6.3, ADVERT 5.3). Decoded airtime is
about 7% of the time, but it comes in bursts: one flood is repeated by about six neighbours within 2-3 s. repeater A
queues its own forward on the first copy and then waits out the rest. The median LBT wait (1.9 s) is about one
burst, and the 14% of gaps won matches about seven contenders. 1500 of 1506 transmits were flood forwards. The 6
direct ones went out on their first CAD. Flood REQs are 37% of receptions; one source hash (`B1`) sent about 12
per hour to three destinations by flood. The adaptive flood jitter (`20 + rand(0, min(5·airtime·factor,
6·airtime, 2000))`, about 0.7 s mean here) comes before the first CAD and is not in the logged wait.

CAD tuning cannot shorten this: the busy readings are packets 8 dB or more above the floor, and the staircase sits at
its knee (§18: -1 at about 4% false busy, -2 at 32%). An 8-symbol CAD (§16) would catch more weak starts, so it reads
busy more often, not less. It is a safety change, not a latency change.

To measure the whole per-hop delay, `q=`/`d=` were added to the LBT lines (§17) and flashed as `...20261110c` at
11:45 UTC; `lbt.stats` before it, since 08:11: clr 489, busy 2256 (82%), rx 1169, max 10.4 s.

**Jitter A/B switch (2026-11-10).** Every forward first waits the adaptive flood jitter (about 1 s mean here),
then CAD; only a busy reading or a hold leads to the 1-10 slot draw from a reception end. With 91% of transmits
meeting a busy channel, the jitter mostly delays when repeater A joins the contention rather than deciding who
goes first. To measure that, LBT-logging builds have `set lbt.jitter slots` (RAM only, `get lbt.jitter`):
`Mesh::computeAdaptiveFloodDelay()` then returns `getCADFailRetryDelay()`, so a forward treats the reception
that triggered it like any other. It covers repeater and room-server flood forwards; direct forwards and
companion floods keep their delays. If per-hop `q` drops without a rise in collisions (RX errors, `rx` share),
the jitter goes (ADR 0007 amendment). The switch was removed with that decision (below).

**Jitter A/B result (2026-11-10, build 20261110d).** Six 20-minute blocks alternating `slots` and `adaptive`,
12:14-14:17 UTC, the first 30 s of each block left out. Per-hop delay is `q` on the `clr` line; all 354 forwards
were floods (repeater A forwarded no direct packet in the 2 h).

| | `slots` (3 blocks) | `adaptive` (3 blocks) |
|---|---|---|
| forwards | 156 | 198 |
| receptions | 1569 | 1968 |
| per-hop median / p75 / p90 | **2090** / 3444 / 5710 ms | 2582 / 3763 / 5797 ms |
| jitter `d` median | 60 ms | 479 ms (mean 583) |
| `q-d` median (LBT wait) | 2033 ms | 2120 ms |
| sent on the first CAD | 29% | 12% |
| CAD busy | 80% | 83% |
| RX errors | 22% | 23% |
| final-gate re-queues (`final`) | 0 | 0 |

Slot mode had the lower median in every pair (1913/2962, 2220/2479, 2020/2471 ms). The saving is the jitter
itself: the wait after it (`q-d`) is the same in both modes, so the jitter added to the delay without shortening the
contention after it. The p90 does not move; the slow tail is long runs of copies, which neither mode shortens.
RX errors (collisions repeater A hears) did not rise. The forward share of receptions is the same (9.9% vs 10.1%), so
the lower count in slot blocks is lower traffic. Limit: one node changed, so a rise in collisions at other receivers
caused by repeater A would not show here; but 71-88% of its transmits already went through the slot draw after a busy
CAD, so slot mode only adds the same draw to the first attempt. With 7 contenders drawing from 10 slots the lowest
slot is unique 68% of the time (simulation), the same odds the retry path already has.

Decision: drop the adaptive flood jitter; a forward waits one slot draw from the end of the reception that
triggered it, and direct forwards take the same rule (they meet the same set of waiting nodes at that reception
end). Not measured for direct forwards here, for want of any. Done the same day, with the window sized by the
contention estimate so dense sites get more slots (LLD 02 §21); confirmed on repeater A with build 20261110e
(LLD 02 §21, confirmation run). A `final` line is a re-queue at the last gate before `startSendRaw()`, not a
drop; the code drops nothing on a busy channel.

## 20. SX126x CAD ran 16 symbols; the CAD length trial (2026-11-10)

**The bug.** `SetCadParams` takes `cadSymbolNum` as a code: 0x00-0x04 for 1, 2, 4, 8, 16 symbols (DS.SX1261-2
Table 13-72; LBM `ral_sx126x_convert_lora_cad_params_from_ral()` maps the same way). The native driver wrote the count
from `lora_modem_config.cad.symbol_num` as-is (`buf[0] = symb_nb`, since 68e2d1f5, 2026-03-23). While LoRaRadio left
the count 0, the driver's default 2 went out as 0x02 and the chip ran 4 symbols by accident. From dc123953
(2026-07-12), which set `LORA_CAD_SYMB_4`, every SX126x board (SX1262, SX1268, LLCC68, STM32WL) ran a 16-symbol CAD, from release 1.16.5.
The LR11xx (`SymbolNum`) and LR20xx (`nb_symbols`) take counts and were right. Fix:
`sx126x_cad_symb_code()` in `0003`. Found while scoping the 8-symbol trial of §16; on air, build 20261110e's clear
verdicts came 47-49 ms after the scheduled start against 31 ms at a true 8 symbols, the 16.4 ms that 8 symbols take at
SF7/62.5 kHz.

What it did, at SF7/62.5 kHz (preamble 32): each LBT CAD and calibration probe took about 33 ms, not 8, and the backoff
slot (12 ms, sized for 4 symbols) was shorter than the CAD, so two ZephCore nodes one or two slots apart could both
read clear. The preamble left after the CAD (§16 table) was about 14 symbols, still above 8, so no packet was lost to
the CAD. At SF9+ (preamble 16) nothing was left: a packet whose preamble began during the CAD was not received,
though the CAD read busy and we did not transmit over it. The blocking-probe wait (`sx126x_cad_timeout_ms()`, sized
from the count) was short of a 16-symbol CAD at SF10+/62.5 kHz and SF12/125 kHz. detPeak: the base took Semtech's
4-symbol correction (-1) while the chip needed the 8/16 one (-2), one count less sensitive; the staircase made up for
it, since repeater A's learned 19 and the three field SX1262s at 19/19/20 (§35) sit at Semtech's 16-symbol value
of 19. Every repeater A measurement in §17-§19 and LLD 02 §18-§21 ran on the 16-symbol CAD; their comparisons
stand, the slot widths quoted there were shorter than the CAD.

**The switch.** `LoRaRadio::_cad_symbols` (default `LBT_CAD_SYMBOLS`) is the requested count;
`lbtCadSymbolsFor(want, sf)` halves it, not below 4, until 8 preamble symbols plus about one for the CAD tail and
restart remain (`want + 9 <= preamble`): 4, 8 and 16 fit at SF <= 8, only 4 at SF9+. `buildModemConfig()` and
`getLbtSlotMs()` use the result, so the slot follows the CAD (12, 20, 36 ms at SF7/62.5 kHz). LBT-logging builds have
`set lbt.cadsym 4|8|16` (RAM only, `reconfigure()`, which also resets the CAD probe stats); `get lbt.stats` ends with
`cad:<n>s` and `get cad.stats` shows `b<base>/<n>s`. A live switch moves the base with Semtech's correction and keeps
the offset; only a boot re-anchors the stored offset to the stored base (`CadController::configure()`).

**Trial (build 20261110f, repeater A).** Six 20-minute blocks, 8, 16, 4, 8, 16, 4, 16:33-18:30 UTC, the first 40 s
after each switch left out; detPeak 19 at 8 and 16 symbols and 20 at 4 (offset 0 throughout). The on-air verdict
times confirm each length: clear 31, 48, 24 ms after the scheduled start; busy 48, 64, 39 ms.

| | 4 symbols (12 ms slot) | 8 (20 ms) | 16 (36 ms) |
|---|---|---|---|
| forwards | 118 | 93 | 137 |
| per-hop median / p75 / p90 | **1800** / 2993 / 4058 ms | 2699 / 4010 / 5723 ms | 3737 / 6184 / 10308 ms |
| block medians | 1869, 1709 | 2899, 2658 | 3697, 3860 |
| median by receptions in ±60 s: <60 / 60-89 / 90-119 / 120+ | 2049 / 1683 / 1252 / 1869 | 2277 / 3047 / 2607 / 2672 | 3731 / 3258 / 3951 / 6323 |
| CAD busy (`lbt.stats` per block) | 74%, 74% | 65%, 64% | 57%, 63% |
| busy followed by a reception (`rx`) | 57%, 55% | 70%, 72% | 83%, 73% |
| sent on the first CAD | 30% | 31% | 35% |
| RX errors | 21% | 19% | 23% |
| probes at the operating rung: busy / false | 3 / 0 of 46 | 6 / 2 of 51 | 1 / 0 of 41 |

Four symbols was the fastest in every block and every load bin, with RX errors in the same 19-24% band, so no rise in
the collisions repeater A hears. It reads busy more often than 8 or 16, not less, and the extra readings are mostly not
followed by a decode: weak or overlapping energy that repeater A cannot demodulate, which it does not transmit over. Its
quiet-channel false busy at the operating rung was 0 of 46 probes. The delay difference is mostly the slot (each
draw and each retry costs a multiple of it); a longer CAD bought nothing visible here. The 16-symbol arm's 48 s wait
was one burst at 18:04 (17.6 s refusal streak), drained at 36 ms per slot. Limits: one node, 40 minutes per arm, and
the miss side (traffic a short CAD fails to see, causing collisions at other receivers) is not observable from one
node.

Decision: `LBT_CAD_SYMBOLS` 4 at every SF, the count §16 and ADR 0007 were written for and the one LR boards always
ran. The trial switch stays in LBT-logging builds for other sites. On upgrade an SX126x unit keeps its stored offset
(stored base and new base are both the 4-symbol base), so it runs one count more sensitive than its 16-symbol
equivalent until the staircase steps; that errs toward more busy readings, never toward talking over traffic.
On repeater A (build 20261110g, 18:36 UTC) the boot re-anchor took the 8-symbol stored base 19 to offset -1, pk 19 at
4 symbols, a rung that read false busy on 24% of quiet probes in the trial (0% at pk 20), so it was set back to
`cad.offset 0` by hand. A field upgrade from 1.16.5-1.18.2 has stored base 20 and keeps its offset, so it lands
on the same over-sensitive rung when its offset was -1; the busy cap (15%) steps it back after enough probes.
Not fixed in code: telling a pre-fix stored base from a post-fix one needs a new prefs field.

**Overnight on 4 symbols (build 20261110g, 18:38-07:34 UTC, no reboot).** 1803 forwards (20 of them direct, the
first repeater A has sent in these runs): per-hop median 1.90 s, p75 3.1 s, p90 4.6 s, max 18.9 s; hourly medians
1.5-2.3 s. By receptions in ±60 s (<60 / 60-89 / 90-119 / 120+): 1662 / 1843 / 2109 / 2235 ms, against build
20261110e's 16-symbol CAD with 12 ms slots at 2170 / 2099 / 2132 / 2545 (LLD 02 §21). Direct forwards waited
32-163 ms (median about 100 ms): one slot draw. CAD verdicts 24 ms (clear) and 40 ms (busy) after the scheduled
start; busy 73%, first CAD clear 34%. 20 `final` re-queues, all sent. The adaptive CAD held offset 0 (pk 20): 3 false
busy in 406 quiet probes, 8% one rung lower. RX errors 24.2% over 18:38-05:19 against 22.0% the night before on
16 symbols, with 50% more traffic (23.9 against 15.8 receptions/min); hourly it ranged 19-28% without following
traffic, so no rise in collisions is attributed to the shorter CAD.

## 21. SX126x driver read against the datasheet (2026-11-11)

The driver and this adapter were read line by line against DS.SX1261-2 rev 2.2, Semtech's LoRa Basics Modem and
RadioLib (the maintainer's audit notes list what matched). What was wrong, and what changed:

**LDRO at SF8/BW15.6.** LDRO is on when Tsym > 16.38 ms, and six SF/BW pairs sit exactly at 16.384 ms: SF7/7.8,
SF8/15.6, SF9/31.25, SF10/62.5, SF11/125, SF12/250. The SX126x driver's `bandwidth_to_hz()` (upstream's table) and
the LR20xx driver's `bw_enum_to_khz()` held the datasheet's figures rounded to 10 Hz. For BW15.6 that is 15630 Hz
against a true 15625, which gives 16378 µs: LDRO off, where the LR11xx driver (Semtech's 15625), this adapter's
airtime (15625) and RadioLib (15.6 kHz, threshold 16.0 ms) all have it on. The header does not carry LDRO, so an
SX126x or LR20xx ZephCore node at `set bw 15.6` + `set sf 8` could not exchange packets with the others (header
decodes, payload fails CRC). The other five pairs came out right: 7810 rounds the safe way, the rest are exact.
Now `zc_lora_timing.h` holds the one bandwidth table (`zc_lora_bw_hz()`, true Hz) and the one rule (`zc_lora_ldro()`),
and all three drivers call them; host test UNIT-LORATIME-005 checks every SF/BW pair against the exact symbol time
and fails on a table rounded to 10 Hz. The adapter keeps its own `bandwidth_to_hz()` (same figures, 125 kHz
fallback). Not tested on air: no two-family pair at SF8/BW15.6 was available.

**SetSleep and Calibrate outside standby.** DS §13.1.1 specifies SetSleep from STDBY only, §13.1.12 Calibrate from
STDBY_RC only. `sx126x_reset_agc()` woke the chip only when BUSY was high (duty-cycle sleep phase); in continuous RX
and in the RX phase of a duty cycle it sent SetSleep and then Calibrate(ALL) with the chip in RX. If the chip
refuses them there, the AGC reset did nothing but restart RX. It now issues SetStandby(STDBY_RC) first. The TX_DONE
handler does the same before SetSleep, because the chip is in FS then (fallback mode 0x40); only with
`CONFIG_LORA_SX126X_NATIVE_SLEEP`, since without it nothing is sent and FS is the wanted state. Whether the chip
tolerated the old order was never measured; the change makes the sequence the documented one. Since 2026-12-21
(Zephyr `8f30dfc72ac`) the chip sleeps only through device runtime PM, which no ZephCore build enables: the
standby-before-SetSleep moved into `sx126x_suspend()`, and after an operation the chip rests in STDBY_RC (§35; in FS after a transmit or a packet, §45).

**SNR in quarter dB.** The Zephyr RX callback carries `int8_t` dB and the driver floored the chip's quarter-dB value
(-9.25 dB read -10), so every SNR we put on the wire (`Packet::_snr`, stats, companion frames, all x4) was a
multiple of 4 and 0.375 dB low on average; `packetScore()` saw the same. `sx126x_get_last_snr_x4()` returns the raw
value, the ops table has `last_snr_x4`, and `rxCallbackStatic()` reads it inside the callback, where the driver
still holds the packet's value. `RxPacket` stores quarter dB. LR11xx and LR20xx leave the entry NULL and report
whole dB rounded to nearest, as before.

**Driver airtime at SF5/SF6.** `sx126x_lora_airtime()` used the SF7+ format everywhere; it now uses 6.25 sync
symbols and no +8 in the payload numerator at SF5/SF6, as `getEstAirtimeFor()` already did. It sizes only the chip
TX timeout and `txWaitBudgetMs()`, both with margin, so nothing visible changes.

**`sx126x_is_receiving()` waits on BUSY.** With the latch clear it reads the IRQ status over SPI, and in a
duty-cycle sleep phase that read waits for the next RX window (up to the sleep period). `Dispatcher::checkSend()`
calls `isReceiving()` before `isRadioReady()`, so the mesh thread waits there and a due transmit goes out at that
window. Left as it is: an early return would turn the wait into a `hold-ready` deferral of a whole retry delay.
Only the header comment, which said non-blocking, was corrected. (Reversed 2026-11-30 on measurement, §31: the
deferral is what that early return does, and it receives and forwards more than the wait.)

**Comments.** Five driver comments described removed behaviour (Calibrate in `sx126x_restart_rx()`, a CAD_RX
cadTimeout that is no longer programmed, 0x08AC being reset by SetRx, the detPeak ceiling derivation) and were
rewritten.

## 22. A bandwidth outside the LoRa set ran as 125 kHz (2026-11-11)

`bw_khz_to_enum()` names a bandwidth by its whole-kHz part and returns `BW_125_KHZ` for anything it does not know,
while every setter and loader checked only the range 7 to 500 (1000 on LR2021). `set radio 869.5,42,8,5` (41.7
rounded up), or 8, 16, 21, 63, 100, was accepted, saved and shown by `get radio`, with the chip on 125 kHz and the
node off the mesh. `zcRadioBwValid()` in `NodePrefs.h` is now the one test, used by `set radio`, `tempradio`, the
observer's `set bw`, the companion and KISS SetRadio commands and both prefs loaders: the whole-kHz part must be a
LoRa bandwidth the build's radio has (`ZC_RADIO_BW_FLOOR_KHZ`: SX126x from 7.8, LR1110 from 10.4, LR2021 from 31.25, SX127x from 62.5; 203/406/812/1000 only on LR2021). Host test
UNIT-LORATIME-006. A node whose stored bandwidth is such a value was running 125 kHz; after the update its loader
rejects the radio params and it starts on the defaults. `bw_khz_to_enum()` keeps its 125 kHz fallback for callers
that have no error path; nothing valid reaches it.

## 23. The Heltec 0x08B5 workaround was lost at the first sleep (2026-11-11)

`CONFIG_ZEPHCORE_SX126X_HELTEC_REG_PATCH` (Heltec V4/V4.3/V4-R8, Wireless Tracker V2, T096, RAK3401 1 W) sets bit 0
of the undocumented register 0x08B5 (MeshCore PR#1398). It was written by the adapter's `post_begin` hook after
`begin()` had started receive, and 0x08B5 was not in the warm-start retention list. `lora_config()` ends in warm
sleep and RX duty cycle sleeps the chip between windows, so the bit reverted within moments; on two V4/V4.3
repeaters the register read 0x04 where 0x05 was expected. PR #114 (lygris) moved it into the driver:
`sx126x_apply_heltec_rx_patch()` runs while the chip is awake and locked, in `sx126x_chip_init()` and at the end of
`lora_config()`; `sx126x_install_retention_list()` adds 0x08B5 as the third entry (of four the chip allows; since §48 it is 0x08A3 instead), so it
survives warm sleep. (The AGC reset, which reinstalled the list after Calibrate(ALL), is gone since 2026-12-21, §36.)
SPI and list errors now fail init and configuration. The retention debug check expects n=4
with 0x08A3 (0x08B5 before §48) when the option is on. Host tests UNIT-HELTEC-001..004 compile the helpers out of patch 0003 against a
fake SPI and warm sleep. The public `sx126x_apply_heltec_reg_patch()` and the ops table's `post_begin` entry, which
had no other user, are removed. Hardware: 0x05 held across boot and transmissions on the two repeaters; no AGC
reset happened in that window, so the post-calibration path is covered only by the tests.

## 24. Build h on the roof: 54.7 h on 4-symbol CAD (2026-11-13)

repeater A ran build `...20261111h` from 2026-11-11 08:05 to 2026-11-13 14:48 UTC on one boot (no backwards `t`),
4-symbol CAD, `cad.offset 0`. Pulled hour by hour from diagsink (284,607 LBT lines; scripts `hrun.py`,
`longhold.py`, `qout.py`, `load.py` in a local script).

| | build h, 54.7 h | build g overnight, 13.4 h |
|---|---|---|
| rx/min (all) | 27.8 | 23.3 |
| RX error share | 22.4% | 24.0% |
| busy share of CAD verdicts | 71.9% | 73.6% |
| busy verdicts with a reception starting within 1 s | 84.0% | 81.7% |
| per-hop `q` (flood clr) median / p90 | 1.81 s / 4.31 s | 1.88 s / 4.63 s |
| forwards per hour | 167 | 140 |

- **By load (`load.py`, receptions in ±60 s):** h 1.59 / 1.80 / 1.90 / 2.00 s for 0-59 / 60-89 / 90-119 / 120+
  against g 1.66 / 1.84 / 2.10 / 2.24 s. Equal or shorter in every bin; by receptions during the wait the two match
  (0.11 / 1.7-1.8 / 2.4 / 4.6-4.8 s). The 4-symbol result holds over days, not one night.
- **Day/night:** each night (00-05 UTC) 14-15 rx/min, busy 69%, error share 21%; each day (07-19) 29-34 rx/min,
  busy 72-73%, error share 22-24%. Busy share hardly moves with load: almost every busy verdict is a decodable
  neighbour, as in §19.
- **Outliers:** 15 forwards waited over 15 s (max 27.0 s, 11-11 12:47, a 48 rx/min hour), none over 30 s.
  68 `final` lines, 53 `gate=rx`, 2 `err=-116` in 54.7 h.
- **Log loss, not radio stalls:** "holds" of 133-403 s that a busy-to-clr count shows on 11-13 12:15-13:06 are
  lost lines: mctomqtt stopped writing its journal for about 2 min (12:15:13 to 12:17:30), then dumped a few
  buffered lines while `t` had moved on 130 s; its log prefix changed in the same minute. Count holds per packet
  (`q`), not from busy to the next `clr`.
- **Not comparable on TX counts:** the flood filter was set at 08:04 on 11-11 (LLD 07 §25), and at the
  2026-11-13 19:11 flash it was found locked (`idkfa off`), so it was off for some unknown part of the run.

**CAD in detail (`cadstats.py`, same boot, 32,392 verdicts, 2026-11-13).**

- **Verdicts:** 71.8% busy, 2 CAD timeouts (`err=-116`), no `relax` (no 60 s starvation), 53 `gate=rx`, 68 `final`.
  Busy share by attempt: 64.8% on the first CAD, 79.2% on the second, then 69-76%. A retry 24-240 ms after a busy
  lands in the same flood burst.
- **Per transmitted packet:** median 3 CADs, p90 8, max 31; 35% go on the first CAD. Directs (31) were busy on 6.5%
  of first CADs, floods on 65%; adverts and ACKs 54%, other types 64-68%.
- **What a busy saw (first match):**
  - 20.3%: the preamble of a packet that was then decoded. Every one fell 0-44 ms from the packet's start (preamble
    74 ms at SF7/62.5 kHz, 32 symbols), never in a payload, so the RX gate keeps CAD out of receptions. CAD costs
    nothing there: RX resumes in time.
  - 39.6% / 27.3%: a decoded packet started 0-300 ms / 300-1000 ms later (flood copies, the undecoded ones weaker:
    median 6 dB over nf against 12 dB).
  - 7.1% a failed reception; 3.1% a header-less preamble; 2.6% nothing within 1 s.
  - Of that last 2.6%, 145 verdicts (0.45% of all CADs) were also under nf + 3 dB: the upper bound for false busy.
- **Busy RSSI:** reads 1-2 are -127 on all 23,270 series, real from read 3 (2 ms), level by read 5 (8 ms):
  median -93 dBm, 7 dB over nf; 9.9% below nf (LoRa detected under the noise), none 30 dB over.
- **Clear verdicts:** median 129 ms after the last reception ended, 17% within 50 ms. 197 TX (2.2%) had another
  node start its preamble in our last 51 ms, and we still decoded it.
- **TX hold (`holdstats.py`, 9,084 flood TX):** `q-d` mean 1.98 s, p50 1.72, p90 4.23, p95 5.53, p99 9.45,
  p99.9 17.3, max 27.0 s. Over 5 s 6.8%, over 10 s 0.81%, over 20 s 8 packets. The drawn delay `d` is under 0.3 s.
  Packets sent on their first CAD (3,173) still have p90 2.7 s and max 27 s. That time is the RX gate waiting out
  receptions, and the queue, not CAD. Directs (33): median 0.02 s, max 4.1 s.
- **Timing:** CAD start to `clr` 24 ms, to `busy` 39 ms (the RSSI series adds 15 ms). Backoff after busy median
  84 ms, 24-240 ms.
- **Noise floor:** -100 dBm median (p1 -102, p99 -96). 93% of changes are 1 dB, 11 are 4 dB or more.
- **By hour:** busy 67-75% in every local hour, while traffic ranges 11-46 rx/min. Header-less preambles
  2.65/min.

Build `...20261113i` (dev at 4f6d0ad4, `+lbtlog`) went on repeater A at 19:11 UTC on 2026-11-13: `cad.offset` re-anchored
to -1 and was set back to 0, `clear stats`, filter left locked, diagpush enabled.

## 25. Build i on the roof: first night (2026-11-14)

Build `...20261113i` on repeater A, 2026-11-13 19:12 to 2026-11-14 06:28 UTC (11.3 h, one boot), pulled in one
`diagq.py range` call (80,474 lines, 52,349 LBT events; `hrun.py`, `cadstats.py`, `holdstats.py`, `holdwhy.py`).

| | build i, 11.3 h | build h, 54.7 h |
|---|---|---|
| rx/min, RX error share | 19.5, 20.8% | 27.8, 22.4% |
| busy share | 70.5% | 71.8% |
| busy on a preamble then decoded / decoded start within 1 s | 19.8% / 69.4% | 20.3% / 67% |
| upper bound for false busy (share of all CADs) | 0.41% | 0.45% |
| flood `q-d` mean / p50 / p90 / p95 / p99 / max | 1.94 / 1.64 / 4.20 / 5.66 / 9.93 / 19.8 s | 1.98 / 1.72 / 4.23 / 5.53 / 9.45 / 27.0 s |
| held over 10 s | 0.94% (16) | 0.81% |

- Same behaviour as build h at lower load: the dev changes between h and i (texts, login) do not touch LBT. Busy
  stays at 61-75% in every hour while traffic runs 11-61 rx/min.
- The 20 UTC hour was a storm (60.8 rx/min, 453 forwards/h): the longest holds (19.8, 14.8, 14.6 s) fall in
  20:21-20:33, with 2-6 of our own packets queued ahead and 41-58% of the window taken by decoded receptions. The
  other cluster is 00:49 (16.1, 13.7, 13.1 s). Same shape as §24: the RX gate and the queue, not CAD.
- Directs (101): busy on 18% of first CADs against 66% for floods, median `q` 0.15 s.
- Our TX hardly hurts our own RX: a failed reception within 150 ms after our TX ended 4 times (0.2%; chance 1.3%).
  41 decoded packets had started their preamble under our last 49 ms.
- Rare outcomes: 18 `final`, 10 `gate=rx`, 1 `hold-ready`, no `err=-116`, no `relax`. Busy RSSI reads 1-2 again
  -127 on every series.
- 118 stretches of 60-160 s without an LBT line, almost all 22-06 UTC at 11-16 rx/min: quiet mesh, not a stall
  (no backwards `t`; across every gap the node's `t` and the Pi's stamps agree within 18 s).

**Third observer (2026-11-14).** A XIAO ESP32-S3 on the bench (same building as repeater A, observer role, listen-only,
`observer.conf;packet_logging.conf;lbt_logging.conf`, 869.618 MHz) logs every decoded and failed reception with
its uptime to a local script (`xiaolog.py`, detached, 30 days / 1 GB). It hears
repeater A at about -73 dBm, SNR +9. Purpose: with the clock fit, repeater A's `clr` verdicts can be checked against
what was on air (CAD misses), which neither repeater A's nor repeater B's own log shows.

## 26. LBT against foreign LoRa traffic: bench test (2026-11-14)

The bench XIAO S3 observer (listen-only build plus the bench-only `tt` CLI command, kept outside the repo as
a local script: `git apply` on dev, then add `boards/common/tx_test.conf` to the observer
build) hears only
repeater A, so it was used as a controlled transmitter. Each trial: a direct TXT packet whose only hop is repeater A
(2-byte hash `BA5E`; repeater A forwards it once with an empty path, nothing propagates), then after 0-60 ms a random
"foreign" packet on given settings, no CAD before either. repeater A's log gives the trigger's end (matched by its
raw bytes) and the CAD verdicts for its forward (route D, len - 2), so each CAD is placed in the foreign packet
from the XIAO's own times (`ttrun.py`, `ttanal.py` in a local script). Run 18:57-19:21 UTC, 540 trials,
439 usable (101 triggers not decoded by repeater A). Foreign at -9 dBm arrives at repeater A at -80 to -86 dBm (nf about
-97); `@10` = +10 dBm, -58 to -60 dBm. CAD window placed from the verdict line (clr -24, busy -40 ms).

| foreign packet | CAD busy, preamble / payload | repeater A sent over it |
|---|---|---|
| control: 869.300 MHz, off channel | 17% / 30% (background traffic) | 23 of 39 |
| ours, sync 0x34, 32-sym preamble | 100% (3) / 98.6% (71) | 3 of 40 |
| same, 8-sym preamble | 100% (3) / 97.4% (78) | 1 of 51 |
| same at -60 dBm, 32 / 8 preamble | 100% / 99.1%, 100% / 96.9% | 1 of 48, 4 of 60 |
| Meshtastic LongFast: 869.525, 250 kHz, SF11 | 82.6% (23) / 94.9% (59) | 9 of 53 |
| 125 kHz SF11 on our centre | 54% (37) / 60% (20) | 29 of 42 |
| 125 kHz SF7 on our centre | 17% (6) / 13% (31) | 40 of 51 |
| 62.5 kHz SF8, MeshCore sync (another preset) | 6% (18) / 33% (33) | 43 of 55 |

- **4-symbol CAD sees payload, not only preamble:** a same-modulation packet repeater A cannot sync to (other sync
  word) is busy on 97-99% of CADs anywhere in it. The RX gate also flags it: 37-52 `fpre` lines per 40-60 trials.
- **What CAD sees is set by the chirp slope (BW²/2^SF), not by the bandwidth:** SF11/250 kHz has exactly our slope
  (250²/2048 = 62.5²/128 = 30.5 kHz/ms), so Meshtastic LongFast, whose 250 kHz band covers our channel, is detected
  like our own traffic (83-95% busy, 82 `fpre` lines) and repeater A mostly waits for it. 125 kHz SF11 (a quarter of
  our slope) is half-seen; 125 kHz SF7 (4x) and 62.5 kHz SF8 (half) are at the background rate: repeater A transmits
  over them as if the channel were free (78% and 78% of trials).
- **Consequence for the roof data:** the 2.6/min header-less preambles (§19, §24) can be LongFast traffic, which
  produces exactly that signature; other-SF MeshCore or 125 kHz SF7 neighbours would not show up in CAD at all.
- **Limits:** one level per variant (-80 to -86 dBm; same-modulation also at -60), nothing near the noise floor;
  20-110 placed CADs per cell; the background busy rate (control) is 17-30% in the same windows and is not
  subtracted. 125 kHz SF11 also caused 12 failed receptions at repeater A in 42 trials.
- **The RX gate's foreign-preamble grace costs almost nothing (checked 2026-11-14, `fprecost.py`, build i night):**
  the SX126x driver holds TX for (preamble + 8) symbols, 82 ms at SF7/62.5, from the first time the gate sees a
  PREAMBLE_DETECTED without HEADER_VALID, then counts an `fpre` and releases. Of 1,739 `fpre` events, 1,272 had a
  packet waiting; the first CAD after the grace was busy in 1,078 (85%): the channel was occupied anyway. Only 194
  forwards (11%) lost up to 82 ms, about 1.4 s per hour in all, against a 1.6 s median hold. Shortening the grace
  would let TX start inside a real packet's preamble-to-header gap (worst case about 40 symbols with our 32-symbol
  preamble), so it stays as is.
- **RX boost (`radio.rxgain`) makes no difference on repeater A (active test 2026-11-14 21:08-21:17,
  `boostact.py`/`boostanal.py`):** rounds boost on/off/on/off, the bench XIAO sending 15 non-forwarded direct
  packets at each of -9/0/10/22 dBm per round. Decoded 90-93% in every cell for both settings (the misses are
  collisions with mesh traffic), RSSI -72 to -41 dBm, SNR 11-12 (saturated) either way; no overload at -41 dBm. The
  bench XIAO cannot reach the weak end (its minimum arrives at -72 to -86 dBm), but there the roof is limited by
  outside noise: nf about -100 dBm against about -120 dBm thermal plus noise figure, behind the SKY66122 LNA, so the
  SX1262's gain step cannot add sensitivity. Boost stays on. (The passive 20-min A/B started 20:34 was stopped.)
  The RAK 1W board has no LNA bypass (SKY66122 CSD and CPS share P0.21; no `lna-bypass-gpios`).
- **Flood probe confirms it at real weak levels (2026-11-14 21:21-21:37, `floodprobe.py`/`floodanal.py`):** the
  XIAO sent 40 GRP_TXT floods on a made-up channel whose path already held 30 random 2-byte hops, so repeater A added
  hop 31, its neighbours hop 32, and the full 64-byte path stopped it there. Rounds boost on/off/on/off. repeater A
  decoded the XIAO's original in 17 of 20 per setting and then neighbours' copies: 72 copies with boost off (4.2 per
  probe, 11 neighbours), 74 with it on (4.4 per probe, 13 neighbours), at RSSI -75 to -96 dBm, SNR -4 to +11. Single
  neighbours swing between rounds (15 vs 10, 4 vs 10, 2 vs 9 for three of them): the copies go out together and
  collide, so per-neighbour counts over 17 probes are noise. repeater B 7 vs 6, at -96 dBm, SNR 0-2.
- By-product: of about 13 neighbours that re-flood a repeater A forward, repeater A decodes 4-5 per packet; the rest
  are lost to each other.

## 27. repeater A and repeater B: delivery, simultaneous starts, CAD (2026-11-14)

First real two-node run: repeater A (build i) and repeater B (build i, serial diagpush) from 13:30 to 21:43 UTC, `clockfit.py`,
`collide.py`, `simstart.py` in a local script. repeater A rebooted once (14:12-14:14 power-diag flash). The
evening includes the bench tests of §26 (18:55-21:37), a few percent of the traffic.

- **Clock fit:** 4,619 packets decoded by both (579/h); residual p50 0.3 ms, p90 0.7 ms, max 1.2 ms in both boot pairs;
  drift -285 ppm (repeater A's 32 kHz crystal, LLD 10 §28) plus a slow wander of -2..+5 ms over 7.5 h, corrected.
  Check: the other node's RX callback lands 2.0-2.1 ms (p10 1.5, p90 2.6) after the computed end of each forward.
- **Delivery of flood forwards is symmetric and low, about 35% each way** (1,637 / 1,590 forwards with bytes known):
  decoded 35-36%; the receiver busy decoding another packet 19-22%; a failed reception at the receiver 19%; nothing
  at all 20-21% (the link is marginal: decoded copies have SNR median +1..+2, p10 0); the receiver transmitting
  itself 4-5%. Delivery barely depends on the receiver's load (33-43% across load bins).
- **Simultaneous transmissions: 2.0-2.1% of each node's transmissions** have the other start while it is on air.
  84 clr pairs within 60 ms; nearly all within ±10 ms (31 at 0-4 ms, 15-17 in each neighbouring 5 ms bin, 5 beyond):
  both CADs ran in the same slot and both saw a clear channel. Adjacent slots do not collide, so the slot covers the
  CAD-to-preamble turnaround. 41 of the 84 are the same packet forwarded by both, 3.2% of the 1,276 packets both
  forwarded, which is what a shared slot draw gives; only a wider window lowers it, at the cost of delay (ADR 0007).
  8 per direction started during the other's payload: CAD misses or attempts without CAD.
- **CAD sees the neighbour at this weak level:** CADs fully inside the other's airtime were busy 93-99% (preamble:
  repeater B 70/75, repeater A 74/75; payload: repeater B 202/206, repeater A 175/184), at SNR around +1.
- **The neighbour's transmissions cost receptions:** 10.2-10.5% of each node's failed receptions end during the
  other's airtime, about twice chance (4.3-5.0%).
- **Overlap:** 1,276 of repeater A's 1,637 known forwards (78%) were also forwarded by repeater B.

**First full night, both nodes (2026-11-14 22:00 to 2026-11-15 09:30 UTC, no bench tests, RX boost on):** the evening
picture holds.

| | repeater A | repeater B |
|---|---|---|
| rx/min, failed share | 25.6, 22.5% | 24.1, 22.5% |
| busy share | 73.9% | 74.3% |
| forwards/h | 157 | 152 |
| flood `q-d` mean / p50 / p90 / p99 / max | 2.40 / 1.90 / 4.97 / 13.6 / 26.3 s | 2.12 / 1.86 / 4.30 / 10.8 / 21.3 s |
| delivery of its forwards to the other | 38.4% (of 1,067) | 35.4% (of 1,073) |
| its CAD inside the other's airtime, busy (preamble / payload) | 100% (49) / 99.2% (126) | 94.0% (50) / 95.6% (91) |
| other starts while it is on air | 2.4% of 1,445 | 1.6% of 1,411 |
| its failed receptions ending in the other's airtime | 11.4% (chance 2.2%) | 9.6% (chance 2.3%) |

- Clock fit: 3,747 shared receptions, p90 residual 0.7 ms over 9.8 h; repeater A's crystal wandered -11..+4 ms on top
  of the -284 ppm (temperature).
- Simultaneous starts: 52 clr pairs within 60 ms, 48 of them within ±10 ms (same slot); 29 are the same packet,
  2.8% of the 1,051 packets both forwarded. Same as the evening (3.2%).
- At night's lower load the neighbour's airtime is a bigger share of each node's failed receptions: 4-5x chance
  against 2x in the evening.
- repeater B's `hrun.py` "hold max 202.8 s" is the busy-to-clr count across lost lines (§24); its per-packet `q` max is
  21.4 s.

## 28. Build l on the roof: repeater A on l, repeater B on i (2026-11-16)

Build `...20261115l` (dev b0d1db10: Zephyr bump with the SX126x patch rebased, small-order key checks, gps firstfix;
same `repeater.conf;packet_logging.conf;lbt_logging.conf`) on repeater A since 2026-11-15 13:52 UTC, settings unchanged
(`cad.offset 0`, pk 20, rxgain on, flood filter). repeater B stays on build i, so the pair is now a build l / build i
comparison under the same traffic. No reboots, faults or new outcomes on either node in either run.

**Afternoon/evening, 2026-11-15 13:53-21:39 UTC (7.8 h):** busy 73.8% / 76.5% (repeater A / repeater B), sent on the first
CAD 32.2% / 30.3%, flood `q` p50 2.1 / 2.1 s, p90 5.4 / 5.0 s, p99 13.8 / 17.6 s. Delivery repeater A→repeater B 33.5%,
repeater B→repeater A 42.2%; simultaneous starts 1.8% / 2.4%, nearly all in the same CAD slot; CAD inside the neighbour's
airtime busy 96%; clock-fit residual p90 0.7 ms. The longest holds (34 s repeater A, 42 s repeater B) came in traffic bursts
at 15:36 and 15:44 UTC on both nodes at once. Every `final` (last-moment RX deferral) was re-queued and sent
0.1-3.9 s later (18 repeater A, 25 repeater B).

**First full night, 2026-11-15 21:00 to 2026-11-16 07:00 UTC (10.0 h, `bl_n3.log` / `obi_n3.log`):**

| | repeater A (l) | repeater B (i) | build i nights (§25 repeater A; §27 repeater A / repeater B) |
|---|---|---|---|
| rx/min, failed share | 22.1, 21.5% | 20.3, 21.4% | 19.5, 20.8%; 25.6 / 24.1, 22.5% |
| busy share | 73.0% | 73.0% | 70.5%; 73.9% / 74.3% |
| forwards/h | 117 | 133 | 157 / 152 (§27) |
| flood `q-d` mean / p50 / p90 / p99 / max | 2.09 / 1.85 / 4.42 / 10.4 / 17.6 s | 1.96 / 1.75 / 3.89 / 9.83 / 36.4 s | 1.94 / 1.64 / 4.20 / 9.93 / 19.8; 2.40 / 1.90 / 4.97 / 13.6 / 26.3 / repeater B 2.12 / 1.86 / 4.30 / 10.8 / 21.3 s |
| held over 10 s | 1.01% (11) | 0.94% (12) | 0.94% (§25) |
| first CAD clear (flood) | 32.2% | 33.0% | |
| upper bound for false busy (share of all CADs) | 0.53% | 0.73% | 0.41% (§25) |
| delivery of its forwards to the other | 34.9% (of 757) | 40.0% (of 858) | 38.4% / 35.4% |
| its CAD inside the other's airtime, busy (preamble / payload) | 100% (24) / 98.7% (76) | 97.7% (44) / 96.7% (90) | 100% / 99.2%; 94.0% / 95.6% |
| other starts while it is on air | 1.8% of 1,154 | 1.2% of 1,318 | 2.4% / 1.6% |
| its failed receptions ending in the other's airtime | 11.5% (chance 2.1%) | 8.8% (chance 1.9%) | 11.4% / 9.6% |

- **Build l changes nothing in LBT.** Every row is inside the spread of the build i nights, and repeater A (l) and repeater B
  (i) match each other under the same traffic. Busy stays at 65-78% in every hour at 12-37 rx/min. Simultaneous
  starts: 33 of 37 in the same CAD slot (start difference p50 4-5 ms).
- Clock fit: 2,586 shared receptions (255/h), drift -285.8 ppm, residual p90 0.7 ms, wander -1.8..+1.6 ms over 9.6 h.
- Our own TX hardly hurts our RX: repeater A had 1 failed reception within 150 ms after its TX ended (0.1%; chance
  1.2%), repeater B 6 (0.5%; chance 1.1%).
- Rare outcomes: repeater A 12 `final`, 4 `gate=rx`; repeater B 10 `final`, 7 `gate=rx`, 2 `hold-ready`. No `err=-116`, no
  `relax`, no `toolong`.
- **repeater B's 36.4 s `q` is the queue, not CAD.** A 56-byte ACK (type 3) queued at 21:04:27 met 9 busy CADs within
  3 s, then about ten other forwards were sent ahead of it during the 21:00 burst (36 rx/min); its final `clr`
  carries `ref=0` because `ref` counts refusals of the packet currently at the head of the queue. So `holdstats.py`
  and `lbtpct.py` file such a packet under "sent on the first CAD / no busy": that row mixes RX-gate waits with queue
  waits. The other long holds (`hrun.py` "hold max" 42-141 s on repeater B) are busy-to-clr counts across glued serial
  lines (§24, §27); per packet, first busy to clr is at most 13.5 s on repeater B and 11.5 s on repeater A.
- Script fixes (2026-11-16, a local script): `hrun.py` now takes only lines with an ISO stamp (repeater B's
  glued lines such as `nf=-9LBT t=…` crashed the night split); `cadstats.py` skips fields a glued line lost (the
  `rx-end` timing and the `nf` percentile crashed). repeater B's noise floor max still reads -1 dBm from a cut `nf=` field.

## 29. A transmit without LBT for `cad.ceiling` (2026-11-19)

Not committed when written. The Dispatcher side and the reasons are LLD 02 §27.

- **Mechanism.** The drivers run the LBT CAD inside `send_async` whenever their stored config has
  `cad.mode == LORA_CAD_MODE_LBT` (SX126x `data->config`, LR11xx and LR20xx `data->modem_cfg`); there is no per-send
  switch. `LoRaRadio::startSendRawNoLbt()` is `sendRaw(bytes, len, lbt = false)`: `_lbt_off` makes
  `buildModemConfig()` ask for `LORA_CAD_MODE_NONE`, set only around that transmit's `configureTx()`.
- **The mode change goes through REST.** `configure()` treats a config without LBT, or one sent while
  `_lbt_off_in_driver` is set, as a mode change: `hwCancelReceive()`, `_in_recv_mode = 0`, a full `lora_config()`,
  as `reconfigure()` does. SX126x `lora_config()` refuses from RX (`sx126x_config_begin()` needs REST), so the
  in-RX direction-only path cannot carry it. The forced send then starts from REST with no CAD. When the TX wait
  thread re-arms RX, `configureRx()` builds the LBT config again; `_lbt_off_in_driver` sends that through the same
  cancel and full config, and stays set until a config with LBT has been accepted, so a failed restore is retried
  at the next configure instead of leaving later sends without LBT.
- **Cost.** Two full configs and an RX restart per forced send, a few a day at the default (LLD 02 §27).
- **SX127x** (LoRa Basics Modem backend) has no driver LBT: `startSendRawNoLbt()` is a plain send there and changes no config.
- **Counters.** A send without LBT is not counted as `clr`; the Dispatcher counts it as `ceil:`.
- **Hardware (2026-11-20).** repeater A (RAK3401, SX1262), 22 h on the build: 7 forced sends. After each one the next
  `busy` refusal (driver CAD) came 0.3 to 25.6 s later and the next reception 0.6 to 1.4 s later, so the restore
  to an LBT config and the RX restart both work. Packet-logging builds have `CONFIG_LOG=n`, so the
  `LBT off/restored` lines and any `config failed` are not visible there. LR11xx and LR20xx are still
  compile-checked only.

## 30. RF diagnostics: `lbt trace`, `lbt scan`, `lbt sniff` (2026-11-26)

**Not in the tree.** The code was kept out of the tree; it lives as
a local patch (with tools, captures and a README there). The paths and
function names below describe the code as it is after `git apply` of that patch.

Why: repeater C (a Station G2 on a hilltop site) fails CRC on about 40% of receptions at every hour, loses isolated frames
(53%) far more than frames inside a burst (30%), shows a per-packet noise spread of 30 dB and CAD busy verdicts with
nothing behind them (22%). Boosted gain off made no difference (user, before 2026-11-26); an SF8-bridge echo and the
board's own WiFi were ruled out from the logs. With LongFast settings (`tempradio 869.525,250,11,5,5`) repeater C logged
header-less preambles at 8/min, the most the 5 s check can show, against about 3/min on repeater A. LongFast
(250 kHz, SF11) and our 62.5 kHz SF7 share the chirp slope (30.5 MHz/s), so a LongFast frame looks to our demodulator
like our own chirps sweeping through the channel. There is no SDR at the site, so the node's own radio is the
instrument. Survey and numbers: the maintainer's notes.

Three commands, compiled only with `CONFIG_ZEPHCORE_LBT_LOGGING`, RAM only, repeater role (`Radio::radioDiag()`,
fenced in `Dispatcher.h`; `CommonCLI` routes `lbt ...`; reference in `docs/CLI_commands.md`):
- `lbt trace <ms> [step_us]`: GetRssiInst on the active channel into a 16 KB buffer, then printed. The envelope is
  the fingerprint: a 250 kHz chirp passes a 62.5 kHz filter for a quarter of each symbol (LongFast: about 2 ms every
  8.2 ms), TDMA spill has its frame rhythm (GSM 4.615 ms, LTE 1 ms), local interference has neither. The loop
  spins on the cycle counter, so the mesh thread is held for the duration (at most 10 s, below the cycle counter's
  wrap on a fast clock); receptions wait in the RX ring.
- `lbt scan` (optional LoRa bandwidth, 7.8 kHz for a fine spectrum): sets the override fields directly and calls `reconfigure()` per step (not `setRadioOverride()`, so the
  CAD visit bookkeeping is untouched), waits `rssi_settle_delay_us()`, takes up to 256 reads, prints order
  statistics (`adapters/radio/rssi_diag.h`, UNIT-RSSIDIAG-001), and restores the own channel. Refused during a
  `tempradio` window and with RX duty cycle on.
- `lbt sniff <sync> [inv]`: `buildModemConfig()` puts the sync word (Zephyr's `sync_word`, expanded by the driver to
  `0x0404 | hi<<12 | lo<<4`: `2b` -> `0x24B4`, `34` -> `0x3444`) and IQ into the RX config while a radio override
  is active; TX configs never carry it. `configParamsEqual()` / `onlyDirectionDiffers()` now compare `sync_word`
  too, so the RX/TX fast path cannot keep a foreign sync word for a transmit. `recvRaw()` prints and drops every
  frame while sniffing. `clearRadioOverride()` clears the sniff state, so it ends with the window. The driver still
  rejects headers without a CRC flag (patch 0003), so LoRaWAN downlinks show only as `rxend err`.
- `lbt fsk <bps|off> [rx_bw_hz] [len]` (added the same day, `CONFIG_LORA_GFSK=y` in `lbt_logging.conf`): while a
  radio override is active, `configure(false)` calls `lora_config_gfsk()` instead of `lora_config()` (Zephyr's
  native SX126x GFSK modem, `sx126x_gfsk.c`; our patch 0003 already skips its LoRa header-CRC check for GFSK) with
  sync word `55 55`, fixed length, CRC and whitening off: the correlator locks inside any sender's preamble and the
  payload is the raw bit stream from there, with the real sync word near its start. `_config_cached` is cleared so
  the next LoRa configure is a full one; TX configures stay LoRa. Not bench-tested against a known GFSK sender (none
  on the bench); validated on repeater C's foreign traffic. Found by the fine sweep (`lbt scan ... 7.8`): repeater C's
  interference is narrowband traffic on the ten ETSI 25 kHz channels 869.4125 + k * 25 kHz, many stations,
  packets 240-440 ms, about 65% occupancy per channel; 869.6125 lies 5.5 kHz from our 869.618 centre.

## 31. SX126x RX-busy query in the duty-cycle sleep phase (2026-11-30)

**Cause.** With the latch clear, `sx126x_is_receiving()` reads the IRQ status over SPI, and in a duty-cycle sleep
phase `sx126x_hal_wait_busy()` holds that read until the next RX window (§21). Measured on the XIAO S3 (SF7/62.5,
`rxduty` 1) with a test thread calling it every 50 ms: about 951 calls per 60 s window, ~18 ms average and 22-25 ms
worst for the calls that read. `checkSend()` calls `isReceiving()` first, so every transmit attempt on a duty-cycled
node was released at the moment the chip woke, and its pre-TX CAD landed on whatever the chip was starting to catch.
Found while reviewing the forwarder (PR 119), whose hold polls the other radio's `is_receiving()`.

**Fix (patch 0003, ADR 0006 amendment 2026-11-30).** With `rx_duty_cycle_enabled`, state RX and BUSY high, the
query returns false under the driver lock without touching SPI, the test the parked-RX watchdog and `get_rssi_inst`
already use (STM32WL: `RFBUSYS`). `isRadioReady()` is `!BUSY`, so `checkSend()` now defers with `hold-ready` and a slot
draw instead of waiting into the window. After a preamble the chip stays in RX with BUSY low (`StopTimerOnPreamble`),
so the latch and the preamble grace run as before. Continuous RX is untouched: BUSY high there still takes the read
and the HAL's wake recovery. Host tests UNIT-SX126X-GATE-001..003 extract the function from the patch
(`tests/support/extract_sx126x_helpers.py`); 001 fails against the previous patch.

**Bench (XIAO S3 repeater, T1000-E sender, 869.413 MHz at 2 dBm, `rxduty` 1).**
- Same 50 ms test thread: worst call 246-249 us (was 22-25 ms), ~1172 calls per window, 21% reported busy (the
  sender's airtime share), 360/360 adverts received.
- 100 flood adverts 0.7 s apart, repeat on, plain builds, run order old, new, old: old received 65, 67, 68 and 45 of
  68 sent (~66%), CAD busy 67-71% of LBT attempts, forwarded 53-58; new received 86 and 85, CAD busy 31-39%,
  forwarded 61 and 65. The same runs with the test thread compiled in gave the same split (64-65 vs 82-91).
This matches §19, where repeater A with duty cycle on had 85% of LBT attempts busy.

**Roof (repeater A, `rxduty` 1 from 06:53 UTC; the dev mornings ran `rxduty` 0, so two things changed).** First hour,
06:54-07:50 UTC against the same hour on 27-29 Nov: RX per repeater C RX 2.02 (1.79-2.09), TX/RX 0.122 (0.086-0.134), RX
error share 0.247 (0.201-0.271), CAD busy per TX 2.28 (2.70-3.05), hold-rx per TX 15.4 (13.2-13.5), clr queue p50
2005 ms (1755-2002), p90 5360 ms (3738-4921). `hold-ready` 2.2 per TX to 08:04 (0-1 per morning before). Overnight
result pending.

**Rejected: `PREAMBLE_DETECTED` on DIO1.** The other way to keep SPI out of the query: route the preamble IRQ to
DIO1 (it was kept off in 6bc3ba74 to avoid noise wakeups, never measured), stamp the grace in the work handler and
answer from memory in every mode. Prototyped and run on repeater A (continuous RX) 2026-11-29 22:12 to 2026-11-30
06:26 UTC. The grace had to grow to preamble + 16 symbols, because a stamp taken at the detection edge left too
little time before HEADER_VALID: with + 8, bench reception under the flood fell to 82-83 of 100 and CAD busy rose to
22-38 (against 88 and 9-10). Overnight against three baseline nights, reception, TX/RX, CAD busy and RX errors were
in range, but `hold-rx` per TX rose from 10.4-11.0 to 13.4, every extra hold ended by its timer with no reception,
and the clr p90 rose from 3.6-4.1 s to 4.6 s: every header-less preamble now armed the grace, where the old poll
saw only those it caught before another DIO1 pass cleared the bit. It changes continuous RX, where nothing needed
fixing, and widens the edge-triggered DIO1 lost-event window; the BUSY test fixes the measured stall alone.

## 32. The SX126x on upstream's shared operation handling (2026-11-30, Zephyr pin `add26c03d61`, ADR 0016)

**Cause.** Upstream moved claiming, waiting, ending and interrupt dispatch out of `sx126x.c` into
`drivers/lora/native/common/lora_radio.c` (Carlo Caione, `8bee9cab8aa`..`83340f830ae`, fixes to `d18a27f75b3`).
Patch `0003` carried its own state machine (atomic state word, CAS entry, message queues, its own DIO1 handler) and
conflicted in 15 places, almost all of them that machine against code upstream no longer had.

**Structure (hybrid, ADR 0016).**
- `0021-lora-radio-hooks` owns `lora_radio.{c,h}`: `lora_radio_config.work_q` (our per-radio DIO1 queue; upstream's
  `lora_radio_data.irq_workq` since 2026-12-13, see §35),
  `lora_radio_op_begin/_end/_abort`, `lora_radio_register_waiter`, `lora_radio_rx_restart` exported and the
  waiter struct in the header, `LORA_RADIO_OP_CAD` with `ops.irq_other`, duty-cycle periods in microseconds (ms
  rounding grew the sleep by up to 1 ms against a catch budget sized in symbols), RX re-armed before the async
  callback, `ops.rx_errors` (failed receptions reach the callback as `NULL, 0`), and an async reception that takes a
  timeout interrupt (the probe's bounded Rx) goes on listening.
- `patches/zephyr-new/drivers/lora/native/sx126x/sx126x_zc.c` holds the ZephCore operations: `zc_claim()` takes the
  radio from rest or from a running reception (kept in `zc.rx_resume`, callback still registered), `zc_release()`
  hands it back to that reception or to rest; LBT send, `.cad`/`.cad_async`, the probe, in-place `recv_async` /
  `recv_duty_cycle_async`, cancel of any reception, `sx126x_is_receiving()`, the parked-RX watchdog and the counters.
  Notes on every IRQ status read (`sx126x_zc_irq_note()`, from the driver's `irq_get`): CAD_RX signal and resolution,
  the HEADER_VALID latch (in a reception only, no terminal bit), terminal resets, the duty-cycle restart count.
- `0003` keeps the chip code: the ops (`rx_start` / `rx_duty_cycle_start` clear IRQ_ALL, reset the gate and
  re-apply the RX gain; `rx_prepare` is upstream's since §36; `rx_read` keeps the zombie, zero-length
  and header-without-CRC rejections; the sleep op issues STDBY_RC before SetSleep), errata, FEM, AGC/retention, CAD
  tables, and the chip-level extension API. `sx126x.c` went from +2369/-306 to +1216/-81 against upstream.
- The adapter (`LoRaRadio`, `LoRaRadioOps`) is unchanged. The interrupt work now holds the radio mutex throughout.

**Behaviour changed on purpose** (§35 has the full list): cancel of a duty-cycled reception wakes the
chip with a raw NSS edge first (closes the 2026-09-19 follow-up); a bus error re-arming a reception ends it (the old
"retry from sleep" was unreachable, `sx126x_restart_rx()` always returned 0); an LBT CAD on a radio at rest puts it
back to sleep; `sx126x_reset_agc()` skips while a transmit or CAD holds the radio; a positive probe with nothing to
stay in returns 1 and rests; a fresh duty-cycle entry writes the RX gain after SetRxDutyCycle; `.cad_async` releases
the radio; the blocking `.send` is upstream's, without LBT. ZephCore uses neither of the last two.

**Tests.** UNIT-SX126X-GATE-001..003 now extract `sx126x_is_receiving()` from `sx126x_zc.c`, assertions unchanged.
UNIT-SX126X-ZC-001..010 pin the operation sequences against a faked `lora_radio` and chip: LBT busy hands the radio
back to the reception (DC and continuous), LBT clear transmits, LBT from rest rests, a CAD with no verdict is stopped
and the reception restored, a positive probe resumes the reception before the waiting caller runs (so its packet is
not lost) and its timeout is not counted as a duty-cycle restart, a free probe or one at rest ends at rest, in-place
re-entry touches no SPI unless the periods change, cancel ends any reception and leaves a transmit alone, the
header latch / terminal reset / restart count, and the two-strike watchdog. `lora_radio.c` is not in the repository,
so the hooks themselves are not host-tested: read every upstream commit to it on a bump (the maintainer's west-update procedure).

**Bench (Wio Tracker L1 companion <-> T1000-E companion, 869.413/62.5/SF7/CR5, 2 dBm, zero-hop adverts).**
- Old Wio firmware, rxduty 1: 50/50 each way at 2 s; both sending every 1 s, 38/40 and 37/40.
- New, rxduty 1: 50/50 each way; both every 1 s 40/40 and 39/40. rxduty 0: 50/50 each way, both every 0.5 s 29/29.
- Contention A/B, both every 0.5 s, 30 each, counted against packets actually sent after the queues drained,
  interleaved new/old/old/new on the same Wio: new 27/27 and 28/28, old 24/24 and 27/27 (old-pin image
  a local tree, new a local tree).
- The CAD probe ran (12 probes) but found no signal on the quiet bench channel, so the probe's stay-in-Rx path, the
  parked-RX watchdog and `reset_agc()` were not reached there; repeater A (live mesh, rxduty 1) runs the new build from
  2026-11-30 13:35 UTC for that.

## 33. The ZephCore operation layer shared by the native radios (2026-11-30, ADR 0016)

When the LR11xx moved onto `lora_radio.c` (LLD 04 §21) the generic part of `sx126x_zc.c` became
`patches/zephyr-new/drivers/lora/native/common/lora_radio_zc.{c,h}`, built by `0021`'s line in `common/CMakeLists.txt`.
Its chip interface, `struct lora_radio_zc_ops`: the interrupt bits (preamble, header valid, header error, timeout, CAD
done/detected, plus three masks: `irq_terminal` ends a reception for the gate, `irq_rx_proof` resolves a CAD_RX as a
packet, `irq_gate` are the sticky bits dropped when a bound runs out), IRQ peek and clear, `lbt()`, CAD start/stop and
the probe's bounded Rx arm, the base peak and its clamps, and the three timings. Two policies differ between the
chips: `dc_no_poll` (LR11xx: the gate never touches the bus in a duty cycle, and a latch past its deadline is dropped
without the clear) and `busy_when_contended` (SX126x: a taken lock during a reception reads as receiving; LR11xx: as
idle, as both drivers did before). The SX126x's `dc_asleep` is its BUSY test (§31). `irq_rx_proof` includes the header
error on the LR11xx, as its old driver counted it.

Layout: the driver data starts with `struct lora_radio_data common`, then `struct lora_radio_zc zc`
(`LORA_RADIO_ZC(dev)`), checked by `BUILD_ASSERT(LORA_RADIO_ZC_LAYOUT_OK(...))` in each driver. `sx126x_zc.c` keeps the
SX126x ops table, the parked-RX watchdog (its fields moved to `struct sx126x_data`) and the `sx126x_ext.h` wrappers.

Change in common behaviour: an in-place switch to new duty-cycle periods now takes the running reception out with the
radio's `stop` op (SX126x: raw NSS wake when BUSY, then STDBY_RC, checked: §35) before re-arming; the SX126x used to send the NSS
wake alone. `send_async` refuses a zero-length payload (the LR11xx did, the SX126x did not).

Tests: `tests/support/lora_radio_zc_fakes.h` is one fake environment for both test files (lora_radio primitives,
chip model, a configurable ops table, a `device` whose `data` converts to both views); the extractor takes the layer
from `lora_radio_zc.c` and the watchdog from `sx126x_zc.c`. GATE-001..003 and ZC-001..010 keep their assertions
(ZC-007 now expects the `stop` before an in-place re-arm); GATE-004 pins the LR11xx policy (no lock and no bus in a duty
cycle, a stale latch dropped without a clear, contended reads idle). 247/247 under ASan/UBSan.

**The LR20xx joins, and chip-driven CAD_LBT (2026-11-30, LLD 05 §22).** The LR20xx moved onto the layer the same day,
so all three native radios share it. Its policy is the LR11xx's (`dc_no_poll`, idle when contended). It added one
optional op, `cad_tx_start(dev, buf, len)`: on a transmit with LBT, `zc_cad_run()` asks the chip for a CAD that
transmits by itself on a clear channel (`zc->cad_tx` records that it did, `cad_tx_signal` carries the async signal),
and falls back to `cad_start` plus SetTx when the op is absent or answers `-ENOTSUP` before touching the chip (the
LR2021: a transmit longer than its 524 ms `cad_timeout`). On a clear verdict `lora_radio_zc_irq_other()` makes the
operation the transmit (`op = TX`, `tx_async_signal`, no `rx_resume`), wakes the sender with 0, and ends the transmit
at once when TX_DONE came in the same pass; afterwards TX_DONE and the chip TX timeout reach lora_radio's TX case like
any transmit. A busy verdict, a CAD error or no verdict give the radio back as before. A plain CAD and the probe never
pass the packet, so they never transmit. ZC-011..013 pin the clear, busy, no-verdict, coalesced-TX_DONE and too-long
cases with the fake ops (`Radio::lr20xxPolicy()`); 250/250 under ASan/UBSan.

## 34. 0x08B5 on every SX1262 (2026-12-07, upstream `5c2e3c09`)

Upstream made `SX126X_REGISTER_PATCH` default on for every `CustomSX1262` ("prevent AGC lockup under strong
off-channel interference"; opt out with `-D SX126X_REGISTER_PATCH=0`). `CONFIG_ZEPHCORE_SX126X_HELTEC_REG_PATCH` is
now `default y if DT_HAS_SEMTECH_SX1262_ENABLED`, and the six `board.conf` lines that set it (§23) are gone. The
devicetree gate matches upstream's scope: SX1262 only, not SX1261/SX1268/LLCC68 (no ZephCore board has those) or
the STM32WL (`st,stm32wl-subghz-radio`, LoRa-E5). The symbol keeps its name; the driver (patch 0003, §23) is
unchanged: the bit is set while awake and locked, kept by the retention list (n=3). Since 2026-12-21 it replaces the AGC reset (§36).
Since 2026-12-28 the option clears 0x08A3 instead (§48).
Cost on the boards that gain it: the third retention entry and two SPI transfers per configure. Not measured on
hardware here.

## 35. Patch 0003: what it changes in the SX126x driver, and why (2026-12-08)

Moved here from the preamble of `patches/zephyr/0003-lora-sx126x-native.patch`, which now carries only the list
of files it owns and a pointer to this section. The text is unchanged apart from its cross-references; each
subsection below was one `== section ==` of the preamble, in the same order. Where it says "this patch" it means
0003; the shared operation handling it sits on is 0021 (§32, §33, ADR 0016).

### Base driver

This driver was forked from upstream v4.4's sx126x, which was then a minimal
blocking LoRa driver, because ZephCore needs an event-driven one carrying the
primitives the mesh dispatcher is built on.  Upstream main has since grown its
own async RX, duty cycle and CAD, and since 2026-11-23 runs every operation
through common/lora_radio.c; how the two relate is in "Rebased onto the shared
operation handling" below.  The driver supplies lora_radio_ops; lora_radio_zc.c
adds the operations ZephCore needs on top of upstream's:

  * DIO1 handling on a work queue, one per instance with its own stack,
    defined with the instance (a node can carry two radios); lora_radio runs
    its interrupt work there through upstream's lora_radio_data.irq_workq
    (since 2026-12-13; before, 0021's own lora_radio_config.work_q).

  * RX duty cycle -- the .recv_duty_cycle_async slot of the lora.h 0.9.0 API,
    with Rx-gain retention across warm sleep (the retention list, DS Sec 9.6),
    StopTimerOnPreamble, and a two-strike parked-RX watchdog
    (sx126x_zc_dc_watchdog_*) that re-arms the cycle after a false preamble
    detect parks the chip in RX.  sx126x_get_dc_timeout_restarts() backs `get
    dc.restarts`.  Window timing is computed by the caller
    (LoRaRadio::startReceive); the driver accepts explicit periods only.  A
    running reception is switched or re-armed in place.

  * CAD as an operation of its own (LORA_RADIO_OP_CAD) -- .cad / .cad_async,
    SF-scaled detection thresholds (sx126x_cad_detect_peak()), and the adaptive
    tuning hooks sx126x_cad_set_peak_offset() / _cad_base_peak() / _cad_probe().
    A positive probe continues into Rx; sx126x_cad_rx_outcome() reports a
    packet (RX_DONE/CRC_ERR), a preamble/header/header error seen with nothing
    decoded (cad_rx_signal, noted on every IRQ status read), or nothing at all.

  * The RX-busy gate the TX path interlocks against: the rx_packet_active latch
    promoted on HEADER_VALID, the SF-aware preamble grace
    (sx126x_preamble_grace_ms()) covering PREAMBLE_DETECTED, and
    sx126x_is_receiving() as the single query -- non-destructive, it never
    clears IRQ bits except to release a bound that ran out.

  * Transmit straight from a running reception: .send_async claims the radio
    from it, runs the LBT CAD, and on a busy channel or a failed CAD hands it
    back to that reception before -EBUSY reaches the C++ caller.  .recv_async
    on a running reception only takes the new callback, so the failure-path
    startReceive() on that side is a no-op.

  * Failed receptions reach the async callback with no data (rx_errors), so
    the adapter counts them.

  * External FEM receive-path select -- the lna-bypass-gpios devicetree
    property, sx126x_set_fem_rx_enable() and the fem_rx_off flag it sets.
    The line is the FEM's LNA-or-bypass select (KCT8103L CTX on heltec_t096,
    heltec_wireless_tracker_v2 and heltec_wifi_lora32_v43), driven as
    (tx || fem_rx_off) and deliberately independent of the chip enable.
    Backs `set radio.fem.rxgain` (default on = LNA in the path = historical
    behaviour).  Read the "FEM receive-path select" section below before
    touching any of it: this is emphatically NOT antenna-enable-gpios, and
    an earlier implementation that gated that pin instead shipped in 1.17.2
    and cost roughly 69 dB of receive sensitivity.

  * Extension API for the C++ adapter (sx126x_ext.h): sx126x_is_chip_busy,
    sx126x_is_receiving, sx126x_set_rx_boost, sx126x_set_fem_rx_enable,
    sx126x_reset_agc, sx126x_get_rssi_inst, sx126x_get_wakeup_time_us, the
    dc-restart counters, the CAD tuning trio, sx126x_lbt_rx_evidence (status
    latched before each pre-TX CAD, last header-less preamble; LLD 03 §19).
    The Heltec RX workaround is applied and retained inside the driver.

In sx126x_hal.c, SX1262 Tx params use a measured-optimal PaConfig table indexed
by requested power (RadioLib PR #1662) instead of the datasheet's fixed
dutyCycle=4/hpMax=7 -- same RF output at lower PA supply current below +22 dBm
-- and OCP is raised to 140 mA, without which the high-power PA is
current-limited to ~14-16 dBm at +22 dBm.

In sx126x_hal_common.c, sx126x_hal_wait_busy() gets a sub-ms busy-wait fast path
ahead of the k_msleep(1) loop (whose scheduler penalty otherwise dominates RX
turnaround), plus a one-shot wake-and-retry recovery before it gives up.

### Band-aware RSSI/AGC calibration (DS Sec 6.1.6)

The SX126x RSSI and AGC gain-tune registers are band-specific.  Semtech ships
the chip calibrated for 868-915 MHz on their EVK and publishes a second value
set for 470-490 MHz (DS rev 2.2 Table 6-4, section added Dec 2024).  We wrote
none of them, so sub-GHz builds ran the 868-915 calibration.

That is not cosmetic.  Per DS Sec 6.1.6 an incorrect RSSI produces "an
incorrect gain selection in LoRa and GFSK mode", which "can result in a missed
detection (packet loss) or decreased resistance to interference".

Register 0x08AC is shared: bits 7:2 are AgcSensiAdjust, bits 1:0 select the RX
gain mode.  The driver's 0x94/0x96 constants therefore also wrote the 868-915
AgcSensiAdjust (0x94 >> 2 == 0x25) at every RX-gain re-apply, which would have
clobbered any calibration installed elsewhere.  All four write sites now build
the byte from the cached per-band value.

The low-band column is the datasheet's 470-490 MHz EVK calibration, applied
below 600 MHz.  It is NOT a 433 MHz calibration -- Semtech publishes no such
column -- but it is the nearest published low-band data and beats leaving the
868-915 tunes in place.  A true 433 figure needs the DS Sec 6.1.6 generator
sweep on real hardware.

Applied from sx126x_config() after SetRfFrequency so a runtime band change
re-selects it, and re-applied after each Calibrate(ALL) alongside the existing
CalibrateImage re-issue.

### DIO1 is a plain input: ESP32 light-sleep wake lives in ZephCore

DIO1 is configured GPIO_INPUT, as upstream does.  Until 2026-09-26 this patch
passed GPIO_INT_WAKEUP on it and, on ESP32 with CONFIG_PM, registered a
pm_notifier that handed the pad back from the RTC IO mux after every light
sleep (rtc_gpio_hold_dis + rtc_gpio_deinit) and ran the DIO1 handler by hand
when the line was still high.  Both are gone, because in Zephyr's ESP32 GPIO
driver GPIO_INT_WAKEUP means an EXT1 wake, and EXT1 was the wrong mechanism:

  * It takes RTC pads only (GPIO 0-21 on the S3).  xiao_esp32s3 (DIO1 on
    GPIO39), station_g2 (GPIO48) and thinknode_m9 (GPIO42) could not wake on
    a packet at all.
  * On the S3 it has one trigger polarity for all of its pins.  ZephCore's
    pm_esp32.overlay also armed the active-low user button, gpio-keys
    configured it first (lower DT ordinal, same init priority), and the
    driver refused DIO1 ("wakeup polarity conflicts with other EXT1 pins",
    invisible without logging).  Every light-sleeping Heltec from 1.17.1 on
    woke only on its RTC timer and the button, and received by polling.
  * Before every sleep the HAL routes each EXT1 pad to the RTC mux, and
    nothing routes it back.

ESP32 light sleep now arms the radio IRQ line and the user button as level
GPIO wakes (ESP-IDF gpio_wakeup_enable(), any pad, per-pin level) for the
length of each sleep, and re-raises the pin interrupt a sleep swallowed, from
ZephCore's helpers/pm_esp32_wake.c.  Nothing here is ESP32-specific any more.
See LLD 13.

### Bound the lifetime of the RX-busy latch (payload-phase deadline)

sx126x_is_receiving() reports "busy" for the whole payload phase from the
rx_packet_active latch, which the base driver sets when HEADER_VALID fires and clears
only on a terminal IRQ (RX_DONE / CRC_ERR / RX_TX_TIMEOUT) or an RX (re)start.

In continuous RX (SX126X_RX_TIMEOUT_CONTINUOUS) there is no symbol timer, so
none of those events is guaranteed to arrive. A HEADER_VALID whose packet never
completes therefore pins the TX gate true forever: the node keeps receiving but
never transmits again until reboot, with nothing in the logs pointing at it. The
duty-cycle parked-RX watchdog does not cover this case -- it is DC-only and
deliberately treats rx_packet_active as a legitimate in-flight packet.

Add header_seen_at_ms, stamped when the latch is promoted, and release the latch
(clearing the sticky PREAMBLE_DETECTED / SYNC_WORD_VALID / HEADER_VALID /
HEADER_ERR bits) once sx126x_max_payload_ms() has elapsed. That bound is the
airtime of a 255-byte explicit-header packet at the current SF/BW with CR 4/8
and LDRO pinned on, plus 25% and 100 ms -- deliberately generous, since firing
early would let TX start on top of a packet that is still arriving.

Arduino MeshCore added the equivalent deadline in 79ef74ea (SX1262) and
0bd871cd (LR11X0); their preamble-phase timeout is already covered here by the
SF-aware grace in the base driver above.

The grace and the payload bound are computed by zc_lora_preamble_grace_ms() and
zc_lora_max_payload_ms() from <zephyr/drivers/lora/zc_lora_timing.h> (copied from
patches/zephyr-new/, shared with the lr11xx and lr20xx drivers and unit-tested on
the host). The CAD_RX probe's SetRx bound is converted with
zc_lora_ms_to_steps24(), which saturates at the 24-bit field: masking it wrapped
the ~273 s SF12/BW7.81 bound to ~11 s.

### Scale the chip-side Tx timeout from airtime instead of a fixed 10 s

Superseded 2026-12-13: the timeout is upstream's 2 x airtime + 100 ms since
e7a567bcaba, and this hunk is gone (see "Rebased onto upstream's operation
rework" below).  Kept for the reasoning against a fixed ceiling.

sx126x_lora_send_async() programmed SetTx with a constant 10000 ms. DS section
13.1.5 is explicit that when the Tx timer fires the transmission is stopped, so
that constant is not a safeguard on slow presets -- it is a truncation.

Airtime of a 255-byte packet at CR 4/8 reaches 17.7 s at SF10/BW31.25, 15.9 s at
SF11/BW62.5 and 28.6 s at SF12/BW62.5. Against a 10 s ceiling those presets lost
every packet from 136 B, 154 B and 76 B up respectively, cut mid-transmission, with
nothing in the log connecting the loss to this line: TX_DONE never arrives, the
timeout handler re-arms RX, and the host wait is what eventually reports it.

Scale as airtime + 25% + 500 ms, floored at the previous 10000 so no preset that
works today gets a tighter deadline. Clamp to 262143 ms: sx126x_set_tx() converts
via SX126X_MS_TO_TIMEOUT (64 steps/ms) and sys_put_be24(), which truncates
silently above that. The ceiling is 262 s against a worst reachable airtime of
~229 s (SF12/BW7.81 at 255 B), so it never binds on a real packet.

### Answer the RX-busy query from BUSY in the duty-cycle sleep phase

In RX duty cycle BUSY is high through the sleep phase, and the IRQ status read
in sx126x_is_receiving() waited in sx126x_hal_wait_busy() for the next RX window:
~18 ms on average, 25 ms worst, per query (XIAO S3, SF7/BW62.5). Every transmit
attempt was therefore released at the start of an RX window, where the pre-TX
CAD lands on the packets the chip is about to catch.

With rx_duty_cycle_enabled, state RX and BUSY high, the query now returns "not
receiving" without touching SPI, under the driver lock (the same test the
parked-RX watchdog and get_rssi_inst use). After a preamble the chip stays in RX
with BUSY low (StopTimerOnPreamble), so the latch and the preamble grace are
unchanged; outside duty cycle BUSY high still takes the read and its recovery.
Bench, 100 flood adverts 0.7 s apart into a duty-cycled repeater: 85-86 received
and 31-39% CAD busy, against ~66% and 67-71% before. See ADR 0006 and §31.

### Stop recalibrating the SX126x on every duty-cycle re-arm

sx126x_restart_rx() ran Calibrate(ALL) on every duty-cycle re-entry -- which is
after every received packet and after every noise header error -- costing ~5 ms
of busy-wait each time, on the receive path, forever.

Worse, it was self-amplifying: Calibrate(ALL) reverts image calibration to the
902-928 MHz default, clears the AGC band calibration added above, resets the
DIO2 RF-switch role and resets StopTimerOnPreamble. Four of the seven steps in
that branch existed only to repair the damage done by the second one.

(Superseded 2026-12-21: the AGC reset and the Calibrate(ALL) on a fresh entry
are both gone, §36.)  The AGC reset itself is NOT being removed. Semtech give warm sleep plus
recalibration as the remedy for a jammed AGC, and sx126x_reset_agc() still does
exactly that. What was wrong was the trigger. Firing on reception is
anti-correlated with need: it runs most often on a busy channel, where the packet
that triggered it has just proved the AGC is working, and no more often on a
silent one, where a desensitised receiver is invisible and nothing else will
reveal it. LoRaRadioBase::agcMaintenance() now drives it from silence instead --
after AGC_IDLE_RESET_MS with nothing heard, when by definition there is no
traffic to lose. Arduino MeshCore reached the same conclusion from the other
direction: its periodic agc_reset_interval ships defaulted to 0 (off).

Per-packet AGC hygiene is unaffected and always came from elsewhere: the RX-gain
write at the end of sx126x_restart_rx() re-applies 0x08AC after SetRx on every
re-entry, which is what actually gives each packet a clean gain state.

StopTimerOnPreamble and sx126x_retain_rx_gain() are kept. The first because
nobody has verified it survives the duty-cycle sleep unaided; the second because
DS section 9.6 states the Rx gain configuration "is not saved when entering sleep
mode with retention activated", making it mandatory rather than insurance -- this
is the one chip of the three where that is true.

### Correct the SetRx timeout constants (DS Sec 13.1.9, Table 13-9)

sx126x_regs.h carried SX126X_RX_TIMEOUT_CONTINUOUS as 0x000000 and
SX126X_RX_TIMEOUT_SINGLE as 0xFFFFFF.  They are the wrong way round.  Table 13-9
gives 0x000000 as "No timeout.  Rx Single mode.  The device stays in RX Mode
until a reception occurs and the device returns in STBY_RC mode upon
completion", and 0xFFFFFF as Rx Continuous.  Sec 13.1.9 step 10 says the same
from the other side: "the chip stays in Rx and looks for a new packet if the
continuous mode is selected otherwise it goes to STDBY_RC mode".  The names came
from the upstream v4.4 driver this is forked from; upstream main has since fixed
them the same way.

Every "continuous" RX here was therefore Rx Single.  The chip parked in STDBY_RC
on each RX_DONE and stayed deaf until the work handler re-armed it -- which is
what the comment at the restart site was already fighting ("Restart RX FIRST --
minimise the deaf window").  The LR11xx and LR20xx drivers, written here rather
than inherited, both pass 0xFFFFFF; the SX126x was the odd one out only because
of the transposed name.

This does not touch duty-cycled nodes, which are most of them.  SetRxDutyCycle
carries its own rx/sleep periods, and DS Sec 13.1.7 makes the return to STBY_RC
after each packet mandatory there ("A packet is detected during the RX window, at
which moment the chip interrupts the host via the RX_DONE flag and returns to
STBY_RC mode"), so the duty-cycle branch of sx126x_restart_rx() is correct and
stays.  The presets that reach the continuous path are SF9 and above, where
preambleLengthForSF() returns 16 symbols and the P > 2D+1 gate in
LoRaRadioBase::startReceive() falls through.

One dependency came with it.  DS Sec 13.1.1: SetSleep "can be sent only while in
STDBY mode".  sx126x_set_sleep() writes SET_SLEEP directly, and the call in the
sync branch of sx126x_handle_irq_rx_done() was safe only because Rx Single had
just parked the chip.  Under true continuous RX it would issue SetSleep from RX,
so that site now does SetStandby(STDBY_RC) first.  Nothing in ZephCore calls the
blocking lora_recv() API -- the mesh always passes a callback -- so this is
correctness for the next caller rather than a live fix.  Upstream main has the
same latent issue in its sync path and was deliberately not copied.

### Move the warm-start retention list off the packet path

sx126x_retain_rx_gain() blind-wrote a one-entry retention list ({0x01, 0x08,
0xAC}) and was called from both duty-cycle entry points -- including the one in
sx126x_restart_rx(), which on a duty-cycled node runs after every received
packet, inside a deaf window DS Sec 13.1.7 already charges ~1 ms of context
restore to.

The list does not need rewriting there.  It lives in retention memory: that is
the whole mechanism, and it is what survives the chip-internal sleep->RX wakes
its entries exist to protect.  Installing it once is sufficient, so
sx126x_install_retention_list() now runs from sx126x_chip_init(), and again after
the Calibrate(ALL) in sx126x_reset_agc() -- the one operation in the driver that
might plausibly disturb it, and one that is off the packet path.

The write itself is replaced by upstream main's sx126x_add_reg_to_retention(): a
read-modify-write that cannot clobber an earlier entry and enforces the
four-register capacity rather than assuming it, plus a bounds guard on the count
byte so a blank or corrupt value cannot index past the buffer (upstream's own
bound since f99e39440bf, 2026-12-13; ours is dropped).  The register
constant is renamed SX126X_REG_RX_GAIN_RETENTION_0 -> SX126X_REG_RETENTION_LIST
to match.

0x0889 (Tx modulation) joins 0x08AC in the list, for the same reason 0x08AC is
there: sx126x_reset_agc() performs a warm-start sleep, and without retention the
Sec 15.1 workaround below would not survive it.

Two comments were corrected in passing.  Both claimed the chip "resets 0x08AC to
power-saving on every SetRx command".  The datasheet does not say that -- Sec 9.6
scopes the loss to warm-start wake from sleep only.  The post-SetRx gain re-apply
is kept, being two bytes of SPI that give each packet a known gain state, but it
is insurance rather than a documented requirement and the comments now say so.

### Verify the retention list on air (debug builds)

Moving the retention-list write to init rests on the list surviving in retention
memory.  That is documented, but it was not measured here, and the failure mode
if it does not hold is the worst shape available: every duty-cycle window after
the first sleep listens at power-saving gain, 3 dB down, with nothing in the log
and no symptom beyond marginal packets quietly going missing.

CONFIG_ZEPHCORE_LORA_RETENTION_DEBUG (off by default, set by
boards/common/debug.conf) reads 0x029F back and compares 0x08AC against what
sx126x_rx_gain_byte() says it should be.  It runs once at install, and after
every duty-cycle packet from the RX_DONE path -- before sx126x_restart_rx()
rewrites the gain, so the value observed is the one the packet was received
with rather than the one about to be reapplied.  A healthy node logs

  retention[install]: list ok n=2 [0]=0x08AC [1]=0x0889

(n=3 on boards with CONFIG_ZEPHCORE_SX126X_HELTEC_REG_PATCH, whose third
entry 0x08A3 the check also verifies)

at boot and "retention[dc-rx]: ok gain=0x.." on the first duty-cycled packet and
every 64th after that; a broken one warns on the first packet following a sleep
and carries a running bad/total tally.

The check costs two SPI reads inside the duty-cycle deaf window, so it perturbs
the timing of the thing it measures.  That is acceptable -- it measures gain,
not timing -- but it is why this is a build option rather than always-on.

### Apply the Sec 15.1 Tx-modulation workaround per transmission

The 500 kHz modulation-quality workaround was applied once, inline in
sx126x_config().  DS Sec 15.1 asks for it "before each packet transmission", and
the register is not free-standing: it is lost on any warm-start wake that does
not retain it, and sx126x_reset_agc() performs exactly such a sleep.  Between two
lora_config() calls -- which the C++ adapter's config cache makes rare -- nothing
re-established it.

Extracted as sx126x_apply_tx_modulation_workaround(), matching upstream main's
name and body so it stops being a rebase conflict, and called from the Tx path
alongside the PA-config re-assert already there for the same class of reason.
Only 500 kHz presets are affected; ZephCore defaults to 62.5 kHz, but `set bw
500` reaches it.

### Report an unsupported bandwidth instead of substituting 125 kHz

Since 2026-12-13 upstream carries the exact bandwidths (9e75f7fe8f2) and this
patch no longer has its own table.

bandwidth_to_reg() and bandwidth_to_hz() returned a silent 125 kHz default for
any enum they did not recognise.  Both now take an out-parameter and return
-EINVAL, matching upstream main's signatures.

This is signature alignment rather than a fix: bw_khz_to_enum() in the C++
adapter normalises to a valid enum before lora_config() is ever called, so the
error path is unreachable from ZephCore and the callers that need a value keep
their previous safe defaults.  The point is that upstream main changed both of
these functions, so leaving ours in the old shape guarantees a conflict on both
at the next rebase for no benefit.

### Two paths that stranded the state machine deaf-and-mute until reboot

Both ended in the same place: data->state left at a value no entry point
accepts, so recv_duty_cycle(), recv_async() and send_async() all fail their
entry CAS and log "Busy" forever.  startSendRaw() misreports the resulting
-EBUSY as "channel busy (LBT), re-queuing", so the log blames the channel and
nothing points at the radio.  Only a reboot cleared it.

**1. sx126x_reset_agc() handed the chip back in IDLE.**  Every entry point CASes
from SX126X_REST_STATE, and that macro is SLEEP whenever
CONFIG_LORA_SX126X_NATIVE_SLEEP is set -- the default.  IDLE satisfies none of
them.  The comment at that line reasoned correctly about CAS(REST->RX) and then
wrote the wrong constant; it only ever worked with NATIVE_SLEEP disabled.

The trigger is silence, which is why it presented as "works, then goes deaf
after a while, reboot fixes it".  LoRaRadioBase::agcMaintenance() fires
hwResetAgc() after AGC_IDLE_RESET_MS (60 s) with no demodulation activity, then
calls startReceive() -- which now cannot re-enter.  It also updates its own
timestamp, so it re-strands itself every 60 s thereafter.

Confirmed on hardware 2026-08-21: "agc: 60000 ms without RX activity --
resetting AGC" at 00:07:47.294 is immediately followed by the first
"<err> sx126x: Busy" at 00:07:48.318, and the node neither receives nor
transmits again.

Now calls sx126x_set_sleep(), which sleeps the chip *and* sets state to SLEEP,
so state and hardware agree rather than merely satisfying the CAS.

**2. A 1 s stall in the same function, once per AGC reset.**  First attributed
to the duty-cycle sleep phase holding BUSY on entry, and a raw NSS poke was added
ahead of the first command on that theory.  Hardware disagreed: the stall
survived it completely unchanged.

The real source is three lines further down.  reset_agc() deliberately puts the
chip into warm sleep, then calls sx126x_set_standby() to bring it back -- but the
chip is in sleep *by construction* at that point, BUSY is held HIGH throughout
sleep, and sx126x_hal_write_cmd() waits for BUSY LOW before it will issue
anything.  wait_busy() therefore burned its full 1000 ms timeout on every AGC
reset before the wake+retry recovery rescued it.  A full second of dead radio
each time, logged as "Busy timeout after 1000 ms, wake+retry" immediately after
every "agc: ... resetting AGC" line.

The wake has to be a raw NSS edge instead: sx126x_hal_wakeup() drives it and the
chip initialises into STDBY_RC on its own with configuration retained (DS sec
13.1.1).  sx126x_ensure_ready() already relied on exactly that property, and its
comment already spelled out the trap -- "Cannot use sx126x_set_standby() here
because the HAL waits for BUSY LOW before sending the SPI command, but BUSY stays
HIGH until the chip is woken by an NSS edge".  That is the second place in this
patch where a correct comment sat beside code doing the opposite of what it said.

The entry poke is kept: one GPIO read, and it covers the genuine
mid-duty-cycle-on-entry case that the first theory was about.

**3. A Tx timeout took the duty-cycle re-arm branch.**  Found by inspection
while chasing (1), not yet observed in the field.  sx126x_handle_irq_timeout()
branched on (rx_duty_cycle_enabled && rx_cb != NULL), and on a duty-cycled node
both hold *during a transmit*: the flag stays set across TX and the mesh never
deregisters rx_cb.  A chip-side Tx timeout raises the same IRQ_RX_TX_TIMEOUT,
so it re-armed the duty cycle and returned -- leaving state at
SX126X_STATE_TX and tx_async_signal unraised, so the sender waits forever and
every later entry CAS fails.  Identical end state to (1), reached from the
transmit side.  The branch is now gated on state != SX126X_STATE_TX; a Tx
timeout falls through to the tail, which sleeps the chip (restoring REST_STATE)
and reports -ETIMEDOUT, and the C++ failure path re-arms RX.

### FEM receive-path select (lna-bypass-gpios)

Adds a devicetree property, lna-bypass-gpios, and the driver plumbing behind
sx126x_set_fem_rx_enable() -- the radio.fem.rxgain CLI knob.  This replaces the
first implementation of that knob, which acted on the wrong pin and shipped in
1.17.2.

Three of our boards carry a KCT8103L (t096, wireless_tracker_v2,
wifi_lora32_v43), and MeshCore's LoRaFEMControl.cpp for each of them is the
reference for what its two MCU lines mean:

  CSD  chip enable.  HIGH whenever the radio is up; LOW only in sleep --
       MeshCore's setSleepModeEnable() drives exactly this pin and nothing
       else.
  CTX  receive-path select.  LOW routes RX through the LNA, HIGH bypasses it
       (variants/heltec_v4/LoRaFEMControl.cpp spells both branches out in
       comments).  Held HIGH during TX, where the receive branch is inert.
  CPS  TX/RX path select -- not an MCU GPIO on any KCT8103L board.  It is the
       SX1262 DIO2 net, which is why every one of MeshCore's KCT8103L targets
       sets SX126X_DIO2_AS_RF_SWITCH=true and defines no CPS pin at all
       (t096 CSD=12/CTX=41, tracker_v2 CSD=4/CTX=5, heltec_v4 CSD=2/CTX=5),
       and why we set dio2-tx-enable on all three.

Beware the naming inversion between the two Heltec front ends: on the GC1109
(V4.2) it is *CTX* that hangs off DIO2 and *CPS* that is an MCU pin (GPIO46,
"HIGH=full PA, LOW=bypass", don't-care in RX), which is why heltec_wifi_lora32_v4
keeps GPIO46 on tx-enable-gpios and has no LNA knob.  On the KCT8103L the two
names swap roles.  Where GPIO46 still appears as "PA_CPS" in a Heltec pin map
for a KCT8103L board, it is a carry-over from that V4.2 map, not a FEM control:
MeshCore's tracker_v2 target does not define or drive it.

Because DIO2/CPS does the path switching in hardware, CTX enables nothing.  Its
only software-visible job is LNA-or-bypass.  Binding it as tx-enable-gpios
produced the right waveform by coincidence -- tx_enable is driven (enable &&
tx), which matches "HIGH in TX, LOW in RX with the LNA" -- and that coincidence
is what sent the first implementation of the knob to the other pin: with CTX
apparently spoken for, "FEM RX gain off" became

  sx126x_hal_set_antenna_enable(dev, enable && (tx || !data->fem_rx_off));

i.e. CSD low during RX.  That is MeshCore's setSleepModeEnable(), not its
LNA-off state.  A shut-down FEM has no through path: the loss is the LNA's gain
plus the off-state isolation of the part, measured on a V4.3 at roughly 69 dB
(-17 dBm to -86 dBm on a 4 m link) against the ~17 dB the bypass path costs.
Reported by a user who could not raise their own repeater from more than 50 m
away after turning the knob off.

So the pin moves to a property named for what it is.  antenna_enable goes back
to plain `enable` -- the RX/TX/sleep state machine owns it -- and the driver
drives lna_bypass as (tx || fem_rx_off), deliberately independent of `enable`:
while CSD is deasserted this line only decides which path the FEM will select
when it comes back, and leaving it in the receive state across sleep is what
lets an ESP32 GPIO sleep-hold keep the RX path intact.

Support is per-board and automatic: sx126x_set_fem_rx_enable() reports false
when lna_bypass.port is NULL, so the CLI answers "Error: unsupported" on every
board whose FEM gain is not software-selectable.  That correctly includes
wifi_lora32_v4 (GC1109, whose CPS is don't-care in RX -- MeshCore's
LoRaFEMControl leaves lna_can_control false on that branch) and excludes, by
construction, boards with a genuine TXEN on tx-enable-gpios (lilygo_tlora_c6,
lilygo_timpulse_plus), where asserting a line during RX would key the PA into a
receive window.

Audited against MeshCore 2026-08-25.  It ships LoRaFEMControl for six variants;
exactly four expose an LNA knob -- heltec_t096, heltec_tracker_v2, heltec_v4
(KCT8103L branch only) and heltec_v4_r8, all KCT8103L, plus station_g3_esp32 on
a different part (P_PRIMARY_LNA_EN).  heltec_tower_v2 uses a KCT8103L but keeps
the same net as a plain TX/RX select and exposes nothing.  Our three
lna-bypass-gpios boards map onto MeshCore's KCT8103L set exactly; we ship no
board where we claim the knob and MeshCore does not, so there is nothing to
scrub.  heltec_v4_r8, heltec_tower_v2 and station_g3 have no ZephCore board.

The knob also applies immediately now, under data->lock -- the same lock
sx126x_set_rf_path()'s callers hold, since this runs on the CLI thread and an
unlocked state read of RX can be overtaken by send_async() taking the chip to
TX.  It is a bare GPIO with no SPI and no chip state behind it, and a node
parked in continuous RX may not make an RX/TX/sleep transition for minutes --
long enough for the CLI to acknowledge a change the radio had not made.

### Bandwidth-aware CAD detPeak base table

cadDetPeak was SF+13 for every configuration.  That is RadioLib's default and
it is a reasonable number, but it ignores bandwidth, and the datasheet does not
justify it: rev 2.2 Sec 13.4.7 gives no table at all, saying only that the
values "must be carefully tested", and defers to AN1200.48 (paywalled).

Semtech's own reference stack does have one.  LoRa Basics Modem v4.9.0,
ral_sx126x.c ral_sx126x_get_lora_cad_det_peak(), brackets on bandwidth:

  BW >= 500 kHz   22 23 25 26 30 31 33 35   (SF5..SF12)
  BW >= 125 kHz   20 21 22 24 24 25 27 27
  below BW125     RAL_STATUS_UNKNOWN_VALUE

followed by a symbol-count correction: -1 at 4 symbols, -2 at 8 or 16, since
more looks at the same correlation reach the same detection quality at a lower
threshold.  We run 4 symbols everywhere and applied no such correction.

SetCadParams takes cadSymbolNum as a code (DS Table 13-72: 0x00..0x04 for 1,
2, 4, 8, 16 symbols), so sx126x_cad_symb_code() encodes the count from
lora_modem_config.  From 2026-07 to 2026-11 the count was written as-is, and
the 4 that LoRaRadio asked for ran as 16 (§20).

The error this leaves is mild on this family -- 1-3 counts per octave of
bandwidth -- which is why SF+13 survived so long.  It is not nil: against the
BW500 column SF+13 is ten counts too sensitive at SF12, and `set bw` accepts
250 and 500.  Contrast the LR11xx, where the same omission costs ~12 counts per
octave and drove field units onto the offset rail.

Below BW125 Semtech declines to tabulate, and BW62.5 is our default preset, so
that gap is where we normally operate.  There we take the BW125 column minus a
constant 1 and let the shared symbol correction apply normally, which happens
to reproduce the old SF+13 heuristic exactly at SF5, SF6, SF7, SF9, SF10 and
SF12, and to differ from it by a single count at SF8 and SF11.

Why not simply keep SF+13, given it was measured right at SF7?  Because SF+13
has a uniform +1 slope and Semtech's measured row does not:

  SF        5   6   7   8   9  10  11  12
  Semtech  20  21  22  24  24  25  27  27    steps +1 +1 +2  0 +1 +2  0
  SF+13    18  19  20  21  22  23  24  25    steps +1 +1 +1 +1 +1 +1 +1

detPeak is empirical PER data; there is no reason for it to be linear in SF,
and we adopt Semtech's shape for BW125, BW250 and BW500 in this very function.
Keeping SF+13 below BW125 would mean the driver used two different SF shapes
depending on bandwidth -- but bandwidth shifts the level, it does not reshape
the curve.  The sub-125 constant (-1 here, against -7 on the LR11xx) is that
level shift; Semtech's row is the shape.

Field agreement: three SX1262s at SF7/BW62.5 -- a house, a roof and a very busy
mountaintop -- converged to 19/19/20 against this row's base of 20, which this
edit does not move.  The only SF8 datum we have (that hilltop, offset +2/+3
against SF+13's 21) points the same way as Semtech's +2 step at SF8.  Nothing
points the other way.

SF+13 was already a 4-symbol figure (RadioLib programs it with CAD_ON_4_SYMB
citing DS rev 1.1 p.92), which is why it was excluded from the symbol
correction.  The sub-125 row is a raw table value like every other bracket, so
it takes the correction like every other bracket -- that is the whole point of
removing the special case.  Net effect: no behaviour change at the default
preset, a real table where there was none at BW250/500, and a one-count move at
SF8 and SF11 below BW125.

The clamp around the adaptive offset moves from 15-40 to SX126X_CAD_PEAK_MIN/
MAX (12-48) and is now exported through sx126x_cad_peak_min/max().  Both halves
matter.  The ceiling has to cover the widest-band base (34 at SF12/BW500 with 4
symbols) plus the full +12 offset excursion, which 40 did not.  The floor stops
two counts above cadDetMin, pinned at 10 everywhere -- a detPeak at or below the
correlator's own noise-estimate floor expresses no threshold at all.  Exporting
it is what stops the C++ staircase exploring offsets that collapse onto one
peak and reading the sampling noise between identical configurations as
curvature; that failure mode is documented on the LR2021 and was observed on
the LR1110.

sx126x_cad_base_peak_cfg() is the single source of truth so sx126x_do_cad(),
the exported sx126x_cad_base_peak() and sx126x_cad_probe() cannot drift: the
base is what `get cad` prints and what the staircase offsets from, so a base
disagreeing with the peak actually programmed would make every rung a lie.

### Rebased onto Zephyr main (2026-09-19)

The pin moved from v4.4-branch (1d9ce23e364) to main (3e8f38faf93), 16,052
commits.  Main had reworked this driver on its own, and this patch was rebased
with git apply --3way (15 conflicting hunks in sx126x.c, 1 in sx126x.h).  The
rebase is deliberately behaviour-preserving ("step A"):

  * Our state machine wins wherever the two overlap.  Main added a parallel
    duty-cycle implementation -- STATE_RX_DUTY_CYCLE, set_stop_timer_on_preamble,
    set_rx_duty_cycle, rx_restart, duty_cycle_enter/start/stop, a blocking
    recv_duty_cycle and its own recv_duty_cycle_async.  All of it is removed
    here.  Ours (STATE_RX plus rx_duty_cycle_enabled, the parked-RX watchdog,
    the busy gate) keeps running unchanged, renamed into the API slot above.
    The blocking .recv_duty_cycle slot is left NULL; nothing in ZephCore calls
    it.  handle_irq_rx_done and handle_irq_timeout are our v4.4 versions
    verbatim.

  * Upstream changes that do not overlap ours were kept as upstream wrote them:
    the SF5/SF6 preamble clamp, validate_config, config->sync_word, the CAS in
    the CW-test path, the STM32WL IRQ and PA fixes, .rssi (sx126x_lora_rssi),
    and the .cad / .cad_async slots.

  * Several sections below were written against the v4.4 base and describe
    aligning with "upstream main".  After this rebase that code simply is
    upstream's, and the patch no longer carries it: the SetRx timeout constants,
    the bandwidth_to_reg()/bandwidth_to_hz() error-returning signatures, and
    the body of sx126x_apply_tx_modulation_workaround().  Our second Sec 15.1
    call, inside sx126x_lora_config(), stays next to upstream's in
    send_async.

  * sx126x_add_reg_to_retention() is upstream's function plus our count-byte
    bounds guard.  Upstream still loops "i < n" on the raw count byte, so a
    blank or corrupt 0xFF indexes past its 9-byte buffer.  That is an upstream
    bug worth reporting.

  * The DIO1 work queue is named through k_work_queue_config.name.  Main
    deprecates writing k_work_q.thread directly.

Step B (2026-09-19), each piece benched on a Wio L1 <-> T1000-E PDR run
with duty cycle on, 50 packets each way, all 50/50 (pieces 1-2 at 2 s and
800 ms gaps, piece 3 at 800 ms):

  1. Upstream's sx126x_set_stop_timer_on_preamble() and
     sx126x_set_rx_duty_cycle() restored verbatim and used by both of our
     duty-cycle entry points instead of open-coded command writes.  Same two
     commands in the same order; at the entry site the RX-gain register write
     now precedes StopTimerOnPreamble (all in STDBY).  The duplicate
     SX126X_REG_RETENTION_LIST / SX126X_MAX_RETENTION_REGS defines this patch
     added to sx126x_regs.h were dropped -- upstream defines both.
  2. Our dc_rx_time / dc_sleep_time fields dropped in favour of upstream's
     data->duty_cycle.rx_period / .sleep_period (same 15.625 us units).
  3. Upstream's sx126x_duty_cycle_stop() and its preamble-length explanation
     restored, and used by the duty-cycle entry's cancel branch (identical
     wake-if-BUSY -> STDBY_RC -> sleep sequence).

Net: +2509/-364 -> +2478/-287 lines against upstream.  Deliberately not
done: replacing our STATE_RX + rx_duty_cycle_enabled model with upstream's
SX126X_STATE_RX_DUTY_CYCLE.  Upstream's enum value already sits in the base
file unused, so the switch would shrink nothing, while rewriting the RX->TX
CAS, busy gate, watchdog and restart paths -- the riskiest code in the
driver.  What this patch still deletes is upstream code ours replaces on
purpose: its duty-cycle driver (ours re-arms RX before running the
callback and has the parked-RX watchdog) and its RX-done/timeout handlers.

Open follow-up, not a reduction: sx126x_lora_recv_async()'s cancel branch
(ZephCore's hwCancelReceive()) issues SetStandby without a raw-NSS wake,
so under duty cycle it can block in wait_busy() until the chip's next RX
window (bounded by one sleep period).  sx126x_duty_cycle_stop() would avoid
that, but it is a behaviour change on paths a PDR run does not reach
(reconfigure, CAD-timeout recovery, runtime rxduty toggle), so it waits for
a bench that exercises them.  Validated so far, on a Wio Tracker
L1 and a T1000-E: 50/50 packet parity with the v4.4 build in both directions,
with RX duty cycle off (2 s gap) and on (2 s and 800 ms gaps).

### Rebased onto the GFSK refactor (2026-10-02, upstream aad9dceddea)

Upstream added a GFSK modem to the driver and, to share code with it, split
sx126x_lora_config() into sx126x_config_begin() and sx126x_config_carrier(),
replaced the open-coded SetPacketParams calls with
sx126x_set_configured_packet_params(), and made sx126x_set_packet_type(),
sx126x_set_rx_gain() and sx126x_set_sleep() non-static for sx126x_gfsk.c.
Ten conflict hunks, all in sx126x.c.  The patch follows upstream's new shape
rather than reverting it:

- sx126x_config_carrier() is upstream's, with one change: it passes
  SX126X_TX_RAMP_TIME instead of SX126X_RAMP_200_US, so the "every site that
  programs TX power agrees on the ramp" rule above still holds, GFSK included.
- sx126x_lora_config() calls sx126x_config_carrier() and then
  sx126x_apply_agc_band_cal().  Before the rebase the band calibration ran
  between SetRfFrequency and SetTxParams; the two are independent, and the
  only ordering that matters (band cal before the RX-gain write) is kept.
- Upstream now issues SetPacketType(LORA) on every config, not only at chip
  init.  Taken as-is.  DS Sec 13.4.2 wants it first in the sequence, which it
  is; everything it could reset (modulation params, sync word, RX gain) is
  written after it in the same function, and packet params are written per
  RX/TX.
- sx126x_apply_tx_modulation_workaround() takes a bool (500 kHz LoRa or not)
  upstream; our extra call in sx126x_lora_config() passes
  config->bandwidth == BW_500_KHZ.  A plain 3-way merge leaves the enum there,
  which compiles and is wrong for every bandwidth.
- sx126x_get_packet_status() keeps upstream's GFSK branch ahead of our 3-byte
  LoRa read.
- The send path keeps upstream's fixed-length GFSK check and uses
  sx126x_set_configured_packet_params(); our duty-cycle start still calls
  sx126x_set_packet_params() directly (LoRa only, as before).
- Upstream's duty-cycle functions stay deleted, as since 2026-09-19, and the
  API table gains .config_gfsk under CONFIG_LORA_GFSK.

CONFIG_LORA_GFSK is off in every ZephCore build, so sx126x_gfsk.c is not
compiled and SX126X_IS_GFSK() is constant false.  (No longer so
since 2026-12-22: ESP32 repeaters with a GDFU target select it, §39.)

### Rebased onto the SX1268/LLCC68 variants (2026-11-08, upstream eee6a309582)

Upstream replaced sx126x_hal_config.is_sx1261 with an enum sx126x_variants
field (SX1261, SX1262, SX1268, LLCC68, STM32WL) and rewrote SX126X_INIT to
take a node id and a variant (DT_FOREACH_STATUS_OKAY_VARGS per compatible)
instead of DT_DRV_COMPAT instances.  Two conflict hunks:

- SX126X_INIT is upstream's, plus our .lna_bypass field in node-id form.
- The high-power branch of sx126x_hal_configure_tx_params() (now SX1262,
  SX1268 and LLCC68) keeps our measured PaConfig table.  The table was
  measured on SX1262; no ZephCore board uses the sx1268 or llcc68
  compatibles, so it is unverified on those parts.

Our two is_sx1261 tests (Sec 15.2 TX clamp, OCP) became
variant != / == SX126X_SX1261, which is what the SX1268 and LLCC68 errata
call for and is the same code path on every SX1262 board.

### Reject a received header that says the payload carries no CRC

In explicit-header mode the received header says whether the payload carries a
CRC (DS Sec 6.1.3.1), and the chip checks the payload CRC only when it does. A
misread header with the CRC flag off therefore delivers an unchecked payload as
a good packet. MeshCore always transmits with CRC on, so with CRC configured on
(packet_crc_disable false) RX done now reads the received header's CRC flag,
register 0x076B bit 4 (DS Table 12-1, "LoRa CRC configuration Rx"), and rejects
the frame like a CRC error when the flag is off. One register read per received
LoRa frame; GFSK and a CRC-off configuration are unchanged. Field evidence and
the other radio families: §15.

### Shared LDRO rule, standby before sleep, quarter-dB SNR (2026-11-11)

Found by reading the driver against DS rev 2.2; the audit notes are in
the maintainer's audit notes and §21.

  * bandwidth_to_hz() now takes its figures from zc_lora_bw_hz()
    (zc_lora_timing.h) and should_enable_ldro() from zc_lora_ldro().  The
    table here held the datasheet's bandwidths rounded to 10 Hz, and 15630 Hz
    put SF8/BW15.6 at 16378 us, under the 16.38 ms threshold, where the true
    15625 Hz gives 16384 us: LDRO was off on this chip and on with RadioLib
    and the LR11xx, and the header does not carry LDRO.

  * sx126x_reset_agc() and the TX_DONE handler issue SetStandby(STDBY_RC)
    before SetSleep.  DS 13.1.1 specifies SetSleep from STDBY only and DS
    13.1.12 Calibrate from STDBY_RC only; reset_agc used to send both with
    the chip still in RX, and TX_DONE leaves the chip in FS (the fallback
    mode).  Whether the chip tolerates the old order was never measured.

  * sx126x_get_last_snr_x4() returns the last packet's SNR in quarter dB.
    The LoRa API's callback carries whole dB, floored.

  * sx126x_lora_airtime() uses the SF5/SF6 packet format (6.25 sync symbols,
    no +8 in the payload numerator) at those spreading factors.

### Rebased onto DIO2 RF-switch GPIOs (2026-11-15, upstream 5728464cb87)

Upstream's sx126x_set_rf_path() now calls sx126x_hal_set_rf_switch() whether
or not dio2-tx-enable is set, so tx-enable-gpios / rx-enable-gpios follow
TX/RX on DIO2 boards too.  This patch already did the same (E22-900M30S RXEN),
with an inline copy of the HAL's two gpio_pin_set_dt() calls in a
dio2_tx_enable branch.  That branch is gone; the function is upstream's plus
the lna_bypass block.  Same GPIO writes in the same order on every board.

### Rebased onto the TCXO error clear (2026-11-23, upstream 2bfb2eef8de)

Upstream added sx126x_clear_device_errors() right after
sx126x_add_reg_to_retention(), where this patch adds its retention-list code,
and calls it after SetDIO3AsTCXOCtrl in sx126x_chip_init() and at the end of
sx126x_ensure_ready() on DIO3-TCXO boards (DS sec 13.3.6: XOSC_START_ERR
latches at reset).  Textual conflict only: upstream's helper comes first, this
patch's block follows unchanged; its added and removed lines are identical
to the previous version.

### Rebased onto the shared operation handling (2026-11-30)

Upstream moved claiming, waiting, ending and interrupt dispatch out of
sx126x.c into common/lora_radio.c (Carlo Caione, 8bee9cab8aa..83340f830ae and
fixes up to d18a27f75b3), with sx126x supplying struct lora_radio_ops.  This
patch no longer carries its own state machine: what upstream's model lacked
for ZephCore went into 0021-lora-radio-hooks (dedicated work queue, exported
op primitives, an op slot for CAD with an interrupt hook, microsecond duty-cycle
periods, re-arm before the RX callback, failed receptions delivered, async RX
that survives a timeout), and the ZephCore operations into sx126x_zc.c.  What
stays here is chip code: the ops, the configuration extras, errata, FEM,
AGC/retention, CAD tables and the chip-level extension API.

Behaviour kept: transmit and CAD from a running reception, LBT with the
reception restored on busy, the probe staying in Rx on a positive verdict,
in-place re-entry of a running reception, the RX-busy gate and its bounds,
the parked-RX watchdog, Calibrate(ALL) on a fresh duty-cycle entry only
(removed 2026-12-21, §36), the
RX gain re-applied on every RX (re)start, standby before every SetSleep.

Behaviour changed on purpose:
  * Cancelling a duty-cycled reception wakes the chip with a raw NSS edge
    first (upstream's stop op): closes the open follow-up of 2026-09-19.
  * A bus error re-arming a reception ends it, as lora_radio does, where it
    was ignored.  The old "retry from sleep" path behind it was unreachable:
    sx126x_restart_rx() returned 0 whatever happened.
  * An LBT CAD that fails or finds the channel busy on a radio that was at
    rest puts it back to sleep; it was left in STDBY_RC.
  * sx126x_reset_agc() skips the cycle while a transmit or CAD holds the
    radio, where it ran regardless, and ends a reception itself.
  * A probe with a positive verdict and no reception to stay in returns 1 and
    leaves the radio at rest; it returned 2 with nothing armed to resolve it.
  * A fresh duty-cycle entry writes the RX gain after SetRxDutyCycle, as the
    re-arm path always did; it wrote it before.
  * .cad_async releases the radio after its verdict; it left it claimed.  The
    blocking .send is upstream's and runs no LBT.  ZephCore uses neither.
  * Interrupt work runs under the radio lock throughout (upstream), so
    sx126x_is_receiving() finds the lock taken more often and then reports
    "receiving" while a reception is in flight, as before.

### Rebased onto upstream's operation rework (2026-12-13, Zephyr 1b0463223f6, PR 130)

Upstream reworked the native operation handling between add26c03d61 and
1b0463223f6 (#127687): a CAD op and back-to-back RX hooks in lora_radio.c
(17ce58d7aed, 033607b106a), tx_start with a timeout and TX timeouts from
airtime (e7a567bcaba), rx_start with a `continuous` flag and host timeouts for
blocking RX (24e1436213e), the time on air shared in lora_radio.c with SF5/SF6
and an unrounded symbol time (780e317dba5, bdfe0dc8fe7, 84648038db2), PM busy
marked between op begin and end (8761687469e).  It also took fixes this patch
carried.  0003 and 0021 no longer applied; PR 130 (Marek Matej) ported both.

What this patch dropped, because upstream now has it:
  * The scaled chip-side Tx timeout (subsection above).  The timeout is
    upstream's rule, 2 x airtime + 100 ms, for the SX126x, LR11xx and LR20xx
    alike (host test UNIT-SX126X-ZC-014).  MeshCore gives up on a send at
    1.5 x its own airtime estimate (Dispatcher.cpp), so the chip timer is only
    a backstop past that and nothing changes on air.
  * The Sec 15.2 TX clamp hunk: d395e83d532 sets TxClampConfig on SPI radios
    as the STM32WL backend did.
  * The SF5/SF6 airtime hunk, and the exact-bandwidth table (9e75f7fe8f2;
    the subsection on unsupported bandwidths below describes the signature
    this patch used to carry).
  * The retention-count clamp: upstream bounds the count byte (f99e39440bf,
    returns -EIO), so the clamp to 0 behind it was unreachable.

What changed in the interface: rx_start() takes `bool continuous`.  Passing
the old 0 (which meant continuous) through would have armed a single
reception.  The microsecond duty cycle keeps upstream's period bound
(a37c39d314b rejects periods above the 24-bit timer), converted in 64-bit math.

0021 now uses upstream's irq_workq, LORA_RADIO_OP_CAD and
rx_rearm_before_callback instead of its own versions, and keeps the exported op
primitives, the microsecond duty cycle, delivery of failed receptions and async
RX that survives a timeout.  A CAD's interrupts go to irq_other: upstream's CAD
handling ends the operation on the verdict, ours hands a clear channel straight
to the transmit.  Moving our CAD onto upstream's cad_start needs upstream to
keep the radio awake after the verdict; not done.

Also in the range, untouched by us: bc8a481bbb7 sets the STM32WL SMPS clock
detection (CLKDE, DS13105 3.9.1) at the end of sx126x_hal_reset() (lora_e5_mini).

Bench, 2026-12-14, at e642f1831c7, on all three native radios: T1000-E
(LR1110), XIAO ESP32-S3 + Wio-SX1262 and the LR2021 EVK LM20A, each A/B
against its pre-PR image, bench channel at 2 dBm, companions.  Same results on
both sides: direct and flood DMs all acknowledged at SF7, 150-character DMs at
SF12/62.5 kHz (about 13 s on air, past the old 10 s floor) all acknowledged
with the same packet counts, zero-hop adverts 120/120, CAD running on all
three, and the same with rxduty 1 on all three.  Record:
westchanges/e642f1831c7_2026-12-13.md §6.

### Rebased onto device runtime PM (2026-12-21, Zephyr 69b0171c042, upstream 8f30dfc72ac)

Upstream moved the SX126x's sleep into device runtime PM.  lora_radio_ops lost
`sleeps`, `wake()` and `sleep()` and gained `void idle()`, which op_end() calls
before it drops the runtime-PM reference op_begin() took; the PM action sends
SetSleep on suspend and wakes the chip on resume; LORA_SX126X_NATIVE_SLEEP is
gone.  Without CONFIG_PM_DEVICE_RUNTIME the references do nothing, so on every
ZephCore build the chip now stays awake between operations (STDBY_RC after a stop or a CAD, FS after a transmit or a packet, §45), where it used
to warm-sleep.  ZephCore radios are almost always in an operation (RX or the RX
duty cycle); the gaps are a transmit's end to the next RX start and a
configuration, milliseconds each.

Upstream's claims all start from no operation.  lora_radio_zc.c also takes the
chip out of a running reception for a CAD or a transmit (zc_claim()), with the
chip possibly in the sleep phase of a duty cycle, and called the old wake() for
that.  0021 keeps `wake` as a ZephCore hook in lora_radio_ops, called only there.
For the SX126x it is the new sx126x_wake(): NSS-edge wake into STDBY_RC and the
TCXO error clear, which is what sx126x_ensure_ready() did with native sleep on
(the default, so the old behaviour); upstream's sx126x_resume() now calls it.  The
LR11xx and LR20xx keep their wake() (standby, hardware reset if refused); their
no-op sleep() became idle().  They have no PM device, so since
2026-12-21 they call it themselves on a claim from rest (LLD 04 §22).  sx126x_suspend() keeps our SetStandby before
SetSleep (DS §13.1.1).

Upstream's `.rx_continuous = true` (1508fcdf573) is removed in this patch.  With
it, a good packet in plain async RX is not followed by a new SetRx: the chip
stays in continuous RX by itself, so the re-arm, its IRQ clear and the RX gain
rewrite are skipped.  None of the three is needed by our code (the RX-busy gate
clears on the terminal interrupt, irq_get clears every bit it read, the gain is
only lost on a warm-start wake), and Arduino MeshCore re-arms after every SX126x
packet (RadioLibWrappers.cpp, ff1d5a12), so the flag was benched before taking
it.  RAK4631 companion receiving zero-hop adverts from the XIAO ESP32-S3, bench
channel, 2 dBm, rxduty 0: with the flag 186/200 paced (1 s apart) and 101/120
back to back, one run 1/20; with an image that differs in that one byte, 200/200
and 40/40.  No loss was counted as a receive error, so the chip saw no header.
In the other direction (the XIAO receiving with the flag) nothing was lost in 9
runs.

The cause is our own CAD probe (found 2026-12-21).  After a positive probe,
lora_radio_zc_irq_other() arms a bounded Rx (cad_rx_arm, SetRx with a timeout)
and gives the operation back as LORA_RADIO_OP_RX.  Such an Rx ends with its packet
(DS §13.1.5, "Single mode with timeout"), and with the flag nobody re-arms it: the
chip rests in the fallback mode, FS, until the next probe or transmit restarts it,
up to 15 s later.  Upstream has no such probe, so its flag is right for upstream.
Measured with one image that switches at run time and probes on demand, adverts
every 0.55 s, counting for 10-12 s after a positive probe:

| After a good packet | Received after a positive probe | Chip mode then |
|---|---|---|
| re-arm (as shipped) | 40 of 40 (2 hits) | RX |
| flag | 4 of 81 (4 hits: the probe's own packet each time) | FS, no IRQ pending, DIO1 low |
| flag, but re-arm after a bounded Rx | 94 of 94 (5 hits) | RX |

Both boards behave the same as receiver; the 9 clean XIAO runs just had no positive
probe, which needs a preamble that has only begun.  DIO1 was low and no IRQ was
pending in the deaf state, so the edge interrupt is not involved.  Without a probe
hit the flag loses nothing (80 of 80).

The flag stays out.  The re-arm it saves takes 0.3-0.4 ms on the RAK4631 (1 MHz
SPI) and 0.2 ms on the XIAO ESP32-S3, against a symbol of 2 ms at SF7/BW62.5, and
taking it needs an exception for the bounded Rx in lora_radio_rx_done().  Whoever
takes it later must add that exception.

Host tests: the lora_radio fake models the new op_begin (no wake) and op_end
(`idle`).  Bench: RAK4631 and XIAO ESP32-S3 companions, DMs and adverts at rxduty
0 and 1, all delivered (westchanges/69b0171c042_2026-12-21.md §5).  LR1110 and
LR2021 built, not benched.

### Stopping a duty cycle: the standby is checked (2026-12-22)

A SetStandby that meets the duty cycle falling asleep is lost on the SX1262 too: the chip keeps cycling while the
driver believes it is in standby (LLD 04 §23 has the LR1110, which hangs). `sx126x_stop()` now reads the chip mode after
the standby and sends it once more. RAK4631, stop timed to the last 0.9 ms of the Rx window: 34 of 400 lost before; 0 of
1600 after. Elsewhere in the cycle none was lost (0 of 1600), and a GetRssiInst at the same moment never stopped the
cycle (0 of 800). The chip never hung. The status masks in `sx126x_regs.h` were wrong upstream (chip mode is bits 6:4,
command status 3:1; DS Table 13-76) and had no user; corrected here. UNIT-SX126X-STOP-001..004.

### Why this is one patch

Five of the sections above shipped as separate files (0011 band-rssi-cal, 0012
dio1-wakeup, 0013 rx-latch-deadline, 0014 tx-timeout-airtime, 0015
drop-rearm-recalibration), each carrying a note that it was "kept separate from
0003 because that patch cannot be regenerated from the tree".  That was true
while 0003 was hand-written: a git diff of the tree returns the union of 0003
and every patch stacked on it, so 0003 alone could not be re-emitted.  Each fix
therefore became a new file, and sx126x.c ended up five patches deep.

Stacking is not free.  0011 injects sx126x_apply_agc_band_cal() inside the
if (data->config_valid) body that the base driver introduces, so its context
lines live inside another patch's added lines.  An in-place edit of 0003 that
was exactly line-count-neutral still broke 0011 on all three of its files, on a
clean tree with the stamp cleared.  Any reflow of a block one patch adds
invalidates every patch anchored in it, and nothing warns you until the next
configure.

Merging removes the failure mode by construction: one patch owns each file, so
no patch can be anchored inside another's added lines.  It also removes a
duplication that had gone unnoticed -- 0003 was last regenerated as a
git diff -- drivers/lora/, which made it a superset of 0001, 0002 and 0004.  At
configure time 0003 failed git apply --check, the stale-file fallback in
zephcore_apply_patches() reset all eight of its files (discarding 0001 and
0002), 0003 re-supplied them, then 0004 failed and reset sx12xx_common.c to
re-apply a hunk identical to the one 0003 had just written.  The result was
correct only because of that fallback.

The cost is rebasability: an upstream change to sx126x.c now conflicts with one
large patch rather than one small one.  In practice four of the five sections
already touched sx126x.c (only the DIO1 wakeup did not), so a conflict there
always meant rebasing the large patch anyway.  Per-change provenance moves from
filenames into the headings of this section.

## 36. The AGC reset is gone (2026-12-21)

The reset existed for one fault: an SX1262 whose AGC locks up under strong off-channel interference and leaves the
receiver deaf. Bit 0 of register 0x08B5 prevents that lockup (§23, §34; since §48 register 0x08A3 does). It is set on every SX1262 while the chip is
awake and kept by the retention list, so the driver no longer has anything to undo. Removed:

- `sx126x_reset_agc()` (warm sleep, Calibrate(ALL), CalibrateImage, retention list, DIO2, gain), its declaration in
  `sx126x_ext.h`, the `reset_agc` entry of `LoRaRadioOps` and the hooks around it;
- `LoRaRadio::agcIdleMaintenance()`: 10 min of silence plus 8 identical floor readings led to a reset and
  `startReceive()`. The frozen-reading counter in the noise-floor sampler had no other user;
- the Calibrate(ALL) block in `sx126x_rx_prepare()`, added by `9282ac8c` as "agc reset on every
  lora_recv_duty_cycle entry". With it go the steps that repaired what it reset: CalibrateImage, the band
  calibration and the DIO2 role. All three are set at init or by every configuration. `sx126x_rx_prepare()` is
  upstream's again, and a fresh duty-cycle entry is at least 5 ms shorter (the block's busy wait).

Kept, although the name says AGC: the band's RSSI/AGC calibration (DS §6.1.6, a register table per band), the
retention list, the RX gain rewrite after SetRx, and the drift recalibration of the LR11xx and LR20xx, which is
specified for temperature and was never an AGC reset.

The silence report (`silence: N s no RX`) keeps its own counters now. They were updated by the AGC watchdog, which
returned early on the LR families, so the report never ran there; it now runs on every family, as its comment said.

**RC64k.** Calibrate(ALL) also calibrated RC64k, the clock that times the sleep phase of the duty cycle, against the
32 MHz reference (DS §9.2). With the block gone that happened at chip init only, until the drift recalibration of
§37 took it over the same day. `ZEPHCORE_LORA_DC_MARGIN_PCT` (5 %) was lowered from 15 % on the argument that recalibration
bounds the drift. At SF7/BW62.5 with a 5 ms TCXO the 5 % tolerates a sleep-timer error of 6.8 %. The datasheet gives
no figure for the drift of RC64k over temperature, and it was not measured here. A duty-cycled SX126x that loses
packets a long way from its boot temperature, and stops losing them after a reboot, would point at this.

**STM32WL (LoRa-E5).** The fix is limited to `semtech,sx1262`, as upstream's, so this board has neither the
fix nor the reset. Upstream still offers its reset there (`CustomSTM32WLxWrapper::doResetAGC()`), off by default
(`agc_reset_interval` 0).

**Upstream** (`ff1d5a12`) keeps `resetAGC()` on a timer, off by default, and applies 0x08B5 again after each one.
`agc.reset.interval` answers `Removed - AGC reset not needed` here; the prefs byte stays for the layout.

**Checked.** Host tests 304/304; ten images over all four radio families build. Bench, RAK4631 and XIAO ESP32-S3
companions with `rxduty 1` on both, 869.413/62.5/SF7/CR5, 2 dBm, zero-hop adverts both ways, paced and back to back:
120/120 on the images before, 192/192 after, no receive errors; 4 of 4 DMs acknowledged. That covers the duty-cycle
entry without calibration at a constant room temperature, not RC64k drift and not strong off-channel interference.

## 37. Drift recalibration on the SX126x, and no wait after a TX (2026-12-21)

**What.** `sx126x_recalibrate()` runs Calibrate(RC64K) and CalibrateImage(band) when `imageCalMaintenance()` sees a
confirmed 5 °C change of the MCU temperature. Before, RC64k was calibrated at chip init only (§36) and the image at
init and on a radio configuration.

**Why these two.** RC64k times the sleep phase of the duty cycle. Image rejection is 54 dB calibrated and 35 dB
uncalibrated (DS table 3-8, typical). The SX1262 datasheet has no temperature rule for any block (the code comment
that credited 10 °C to its §9.2.1 was wrong); the LR11xx UM §2.1.3 asks for an image calibration after more than
10 °C, and the block is the same kind. PLL and ADC have no temperature advice, RC13M clocks no radio timing.
Calibrate(ALL) is avoided: it returns the image calibration to 902-928 MHz and needs repairs afterwards (§36).
Semtech's LBM, RadioLib and Zephyr do not repeat any of this on temperature.

**Not at the end of a TX.** The answer to what was just sent may already be on the air, the chip is at its warmest,
and it would follow the traffic instead of the temperature.

**How.** In place, under the driver lock: standby (the command is specified from STDBY_RC only, DS §13.1.12), RF path
off as at configuration, the two calibrations, RF path on, `lora_radio_rx_restart()`. The reception keeps its
callback and periods. It refuses with `-EBUSY`, doing nothing, unless the radio is in RX with no packet arriving.

**The 60 s wait after a TX is gone, for every family.** It kept PA heat out of the reading, but it had no upper
bound: a node that transmits at least once a minute never read its temperature. The reading is the MCU's, the change
has to be 5 °C and confirmed, and a needless recalibration costs one RX restart. PA heating of the MCU sensor was not
measured.

**A refusal is no longer counted as done.** The LR11xx and LR20xx functions returned nothing when they deferred, and
the adapter stored the new temperature anyway, so the recalibration was lost until the next 5 °C. `recalibrate`
returns an errno now and the adapter tries again after `IMAGE_CAL_CONFIRM_MS`.

**Not covered.** Boards whose devicetree names no MCU temperature sensor (classic ESP32, LoRa-E5): `getMCUTemperature()`
returns NAN there and the calibrations stay as of chip init.

**Deaf time**, measured with a temporary hook (BUSY low after each step):

| | RAK4631, TCXO delay 5 ms | XIAO ESP32-S3 + Wio-SX1262, 10 ms |
|---|---|---|
| Calibrate(RC64K) | 5.4-5.6 ms | 10.9-11.0 ms |
| CalibrateImage | 7.5-7.7 ms | 12.0-12.3 ms |
| back in RX | 5.8-6.0 ms | 11.1-11.4 ms |
| whole call | 19-20 ms | 34-35 ms |

Each step starts the TCXO again, which is most of it. The preamble at SF7/BW62.5 is 32 symbols, 65 ms, so a packet that
starts during the gap is still caught. Single calls took up to 64 ms with the host busy. LR11xx and LR20xx were not
measured; the LR11xx function contains a fixed 10 ms settle on top of its calibrations.

**Checked.** GetDeviceErrors stayed clear after both calibrations, with the TCXO behind DIO3, and the band calibration,
0x08B5, 0x0889 and gain registers read the same before and after. With one node told to recalibrate every ~90 ms, on
the receiver and on the sender, `rxduty` 0 and 1 on each: 176 of 176 adverts, no receive errors, 280 recalibrations,
526 refusals. The temperature path itself ran with its thresholds shortened: 74 of 74. Not tested: a real temperature
change, the drift of RC64k, and any LR11xx, LR20xx or STM32WL board (build only).

## 38. A transmit whose end is never reported is given up (2026-12-22)

**Gap.** Since `c6e4958c` the ZephCore transmit (`lora_radio_zc_send_async()`) did not arm lora_radio's `tx_watchdog`,
which upstream's own `lora_radio_send_async()` does ("Nobody waits to give up on it"). If the radio reported neither
TX_DONE nor its own TIMEOUT, the operation stayed TX for good: the adapter's wait ran out and called `startReceive()`,
which got -EBUSY, and a cancel ends receptions only. The node was deaf and mute until a reboot. Never seen in the field.

**Fix.** `zc_tx_watch()` arms the watchdog for both kinds of transmit (SetTx, and the CAD -> Tx the LR2021 does itself).
The deadline is the radio's own limit (twice the airtime plus 100 ms) plus 500 ms, not upstream's 5 s: it must pass before
the adapter's wait (twice the airtime plus 1 s, at least 5 s), so that the adapter gets -ETIMEDOUT and re-enters its
reception. Given up later, the radio would be at rest with nobody to start the reception.

**One retry, and only for a frame that did not go out** (added later the same day; the first version dropped the packet,
as upstream's Dispatcher does). TX_DONE tells the cases apart: at the abort it was set in every run where the frame was
sent and only its interrupt was swallowed, and clear in every run where the frame never left. So:

- `lora_radio_op_abort()` (patch 0021) ends an abandoned TX with 0 when TX_DONE is pending. It counts as sent, airtime
  included, and is not repeated. Flags that cannot be read mean "not sent".
- `Dispatcher::loop()` puts a packet the radio failed to send back at the front of the queue, once
  (`Packet::_zc_tx_retried`, cleared when first queued). The retry passes every gate again; the `cad.ceiling` clock is
  cleared, so it does not skip the LBT. A second failure drops the packet. This covers every failed transmit, the
  chip's own TX timeout included.
- No airtime is charged for the failed try, and `logTxFail()` runs for each. LBT-logging builds print `txfail` /
  `txfail-drop` (§17); no other build of a server role shows it by default.

**When a transmit counts as failed.** The radio's own timeout ends it after 2 x airtime + 100 ms; if even that is not
reported, the watchdog does 500 ms later. Bench, 130 bytes at SF7/BW62.5/CR5: 1.57 s from `clr` to `txfail`. At this
preset about 1.1 s for 50 bytes and 2.3 s for a full packet.

In normal operation nothing is added to a transmit: the watchdog is a timer cancelled at TX_DONE.

**Bench** (T1000-E LR1110, RAK4631 SX1262, EVK LR2021; bench channel, 2 dBm; temporary hook, one zero-hop advert each):

| Failure | without the fix | with it |
|---|---|---|
| TX_DONE interrupt swallowed | still TX after 9 s, then heard 0 of 5, sent 0 of 3 | in Rx 1.4-1.6 s after the start, 5 of 5, 3 of 3 |
| standby right after SetTx, so no interrupt at all | not run | the same |

The abort itself takes 0.3-0.5 ms. With a chip that no longer answers it takes the HAL's BUSY waits (seconds) on the
system work queue, as in upstream; not run. Host test UNIT-SX126X-ZC-015.

**Bench of the retry** (RAK4631 SX1262 and EVK LR2021, same set-up, 3 runs of each case on each node; the LR1110 was
not attached, its driver ends a transmit through the same shared code):

| Case | peer heard | node counted sent | given up |
|---|---|---|---|
| no fault | 1 | 1 | 0 |
| sent, end not reported | 1 | 1 | 1 |
| not sent on the first try | 1, 1.3-1.8 s later than without a fault | 1 | 1 |
| not sent on any try | 0 | 0 | 2, then dropped |

The node heard its peer afterwards in all 24. Host tests UNIT-LORA-ABORT-001 (extracted from patch 0021, which is
generated with `-U4` for that), UNIT-DISPATCH-036, and -002 and -016 changed from "dropped" to "retried once".

## 39. GFSK for the GDFU target: `sx126x_set_gdfu_link()` (2026-12-22, PR #140; LLD 08 §30, ADR 0021)

`start gdfu` (ESP32 repeaters) drives the radio through Zephyr's `lora_config_gfsk()`, `lora_send()` and
`lora_recv_async()`, not through `LoRaRadio`: the mesh and the adapter do not run in that mode. Zephyr's GFSK framing is
not the one GDFU peers use, so patch 0003 gains a switch, declared in `sx126x_ext.h` and set before
`lora_config_gfsk()`. The patch now also owns `sx126x_gfsk.c`.

| | LoRa API's GFSK | with the GDFU link |
|---|---|---|
| CRC | 2 bytes, inverted (0x06) | 2 bytes, not inverted (0x02) |
| Whitening seed | 0x01FF | 0x0100, the chip's reset value |
| Preamble detector | 8 bits | 16 bits |
| Stop outside a duty cycle | STDBY_RC | STDBY_XOSC, so the TCXO keeps running |
| Between operations | runtime PM may suspend the chip | held awake by one `pm_device_runtime_get()` |

- **Continuous reception runs on.** The frames of a fast-link burst follow each other within a millisecond, and a second
  SetRx would cut off the next one. `sx126x_rx_start()` returns at once while `gdfu_receiving` is set;
  `sx126x_idle()`, which ends every operation, clears it.
- **Bug fixed on the way.** `sx126x_send_packet()` re-applies the TX parameters for each transmission and took power and
  frequency from the LoRa configuration, also for a GFSK frame. It now takes them from the configuration of the modem
  in use. No earlier build could meet this: the target is the only GFSK user in the tree (`lbt fsk` of §30 is not in it).
- **LoRa is unchanged:** `gdfu_link` is false outside the mode, and the target leaves the mode by a reset.
- **Tests.** UNIT-SX126X-STOP-005 pins the standby mode with and without the link. The rest of the switch is register
  writes and has no host test; it was exercised by the updates over the air in LLD 08 §30.
- The LR11xx and LR20xx drivers have no such switch, so those boards have no GDFU target.

## 40. RX gain set while not receiving; the active SF in `packetScore()` (2026-12-24, audit 05 items 3.28, 3.29)

- **RX gain.** `LoRaRadio::setRxBoost()` handed the setting to the driver only in receive mode. During a transmit it was
  stored in the adapter alone and never sent again, so `set radio.rxgain` answered OK and changed nothing until the reboot. The
  adapter now always calls the driver, which decides:
  - SX126x (patch 0003): `sx126x_set_rx_boost()` stores it under the lock and writes 0x08AC only during a reception; every RX entry
    (`sx126x_rx_start()`, the duty-cycle arm) writes it anyway. Before, it wrote in any state.
  - LR11xx: `lr11xx_rx_prepare()` compares what the chip has (`rx_boost_applied`) with what is wanted. It used to write only
    "on", so switching off outside a reception would have been lost in the driver too.
  - LR20xx: unchanged; its modem configuration sends the RX path with the gain at every RX entry.
- UNIT-RXGAIN-001 (SX126x) and 002 (LR11xx) run the driver functions. The LR20xx has no such test. Not run on hardware.
- **`packetScore()`** used the saved SF, so with `tempradio` the score in the observer's and uplink's packet messages was computed
  for the wrong one. It takes `getActiveSpreadingFactor()`. Nothing else uses the score.

## 41. One end for a transmit; boot prefs in the radio (2026-12-24, audit 05 section 6.3)

- `txWaitThreadFn()` had the end of a transmit four times (signal already raised, timeout, signalled, poll error). `finishTx(done)` is the
  one copy: latch, `onAfterTransmit()`, RX re-arm, `_tx_active`, callback, in that order. The separate check for an already raised signal is
  gone, because `k_poll()` returns at once for one. Nothing else changed; the timeout path still leaves the signal, which
  `startSendRaw()` resets.
- `LoRaRadio::applyBootPrefs()` applies RX gain, FEM, duty cycle, CAD and side detectors from the prefs the radio already has. It
  replaces a copy in each of `main_companion.cpp` and `server_main_common.cpp`. It returns true when the CAD offset was re-anchored
  and the prefs have to be saved.
- **Not done: the thread itself** (6.2.5, 2 KB of stack and 152 B). A work item on the system work queue would do its job, but the RX
  re-arm would then wait for whatever runs there (display renders, bond writes), and the node is deaf until it has run.

## 42. The TCXO stays on into the LBT CAD (2026-12-25)

Timed on a RAK4631 (SX1262, SF7/62.5, TCXO start-up 5 ms), from leaving RX to on air, 23.5 ms: 5.6 ms from SetCad to the CAD's start, the 4-symbol CAD, 1.6 ms
of SPI, 6.6 ms from SetTx to the PA. Both start-ups are the TCXO: STDBY_RC switches it off, so it starts over before the CAD and, as the chip always ends a
CAD in STDBY_RC (GetStatus 0x22), again before the transmit.
- **Change (patch 0003):** `sx126x_stop()` goes to STDBY_XOSC when a CAD or a transmit takes over the reception (`common.op` is already theirs), and
  `sx126x_cad_start()` uses STDBY_XOSC. A stop that ends in sleep, or for a calibration, which the datasheet specifies from STDBY_RC, is unchanged; so is a
  duty-cycle stop, whose check looks for STDBY_RC. Saves 5 ms per attempt, 10 ms on the boards with a 10 ms start-up, and the same amount of deaf time on every CAD.
- **The datasheet describes SetCad from STDBY_RC.** Checked with alternating CADs in both modes: 380 (RC) and 379 (XOSC) of 400 detected under traffic, 2 and 2 of
  200 on a quiet channel, no errors. RadioLib allows it too (`standbyXOSC`).
- **On air:** due to `clr` 24 ms on repeater A before, 17 ms on the RAK4631 after (41 forwards, quiet channel).
- **Not done: the second start-up.** Exit mode 0x10 (CAD_LBT, the chip goes on to transmit itself) is in Semtech's driver but not in the datasheet, and
  boards with a host-driven RF switch cannot use it. It would also shorten CAD end to preamble, about 8 ms now against the 3 ms in `LBT_TURNAROUND_US`.
- UNIT-SX126X-STOP-006. Also run on the Wio Tracker L1 (host-driven RXEN): 72 messages between it and the T1000-E, all delivered and acknowledged.

## 43. A due transmit wakes a sleeping duty cycle (2026-12-25, ADR 0006 amendment)

§31 made the RX-busy query return at once in the sleep phase, which left a due packet to `hold-ready`: a full slot draw although nothing was being received,
several times in a row at worst. `isRadioReady()` now says ready while the duty cycle is enabled, and `lora_radio_zc_send_async()` wakes the chip. Bench, RAK4631
repeater, 40 floods from a T1000-E plus a second sender and a second repeater, about 70 forwards per run:

| | median due to on air | longest | `hold-ready` |
|---|---|---|---|
| `rxduty` 1 before | 1066, 941 ms | 2971, 2889 ms | 22 per 70 forwards |
| `rxduty` 1 after | 623, 579, 353 ms | 1654, 1655, 2292 ms | 0 |
| `rxduty` 0 | 549, 551 ms | 1987, 2123 ms | 0 |

Receptions 118-123 in every run, no errors. Not measured on a roof. The adapter does not build on the host, so there is no host test. The UI's radio page shows
RDY instead of flickering to WAIT in the sleep phase.

## 44. CAD counters are halved per probe count, not per time (2026-12-25)

The counters were halved every 6 h. A staircase step needs `CAD_STEP_MIN_PROBES` (120) on the operating rung and on a neighbour, and a neighbour gets a
quarter of the probes: at `probe.interval` 90 s and more it never reached 120 between two halvings, so auto CAD stood still without saying so (allowed up
to 255 s; default 15 s). The busy cap, which needs 120 on the operating rung, had the same limit at longer intervals.
- **Fix:** `CadController::recordProbe()` halves all rungs every `CAD_STATS_DECAY_PROBES` (1440) probes, which is 6 h at 15 s when every probe runs. The timer, its wake
  and the old overflow guard at 0xFFF0 (no longer reachable) are gone. On a busy channel, where many probes are skipped, the window is now longer than 6 h.
- **Simulation** (a bench script, repeater A-like curve, started three rungs too low, busy cap off): 90, 120 and 255 s stayed at the wrong level
  for 10 days before; now all recover. At 20 s: 93% of the time on the knee, 1 step a day (88-94% and 2-3 before).
- UNIT-CAD-009. The old overflow checks in UNIT-CAD-008 went with the guard. Built for all four radio families; run on the RAK4631 (counters move).

**The whole CAD path was read for this.** repeater A, 2026-12-22 to 12-25, 32,035 LBT CADs, 68.4% busy (`q*.py`): a packet starts within 1 s of 91.5% of busy verdicts,
against 55% 3 s later and 41% 5 s later. That holds at every signal level, also below the floor (90%), so weak busies are real packets. 0.9% of CADs were busy with neither
a packet nor energy 3 dB over the floor; counting every busy without a packet as noise gives at most 10%. Refused CADs are 16.5% of the wait, receptions and the draw after them 75%.
Ignoring signals under the floor would save at most 14% of the wait, under floor + 3 dB 31%, at an unknown cost in collisions: left alone (decided 2026-12-25).
Misses cannot be read from one node; the last two-node figure is §27/§28 (93-100% detected).

## 45. SX126x mode changes against the datasheet (2026-12-25)

Every transition of the current driver (shared layer `lora_radio.c` / `lora_radio_zc.c`, `sx126x.c`) against DS.SX1261-2 rev 2.2, with a temporary measuring build on a
RAK4631 (SX1262, TCXO delay 5 ms, SF7/62.5).

| Transition | What the driver does | Datasheet | Measured |
|---|---|---|---|
| TX -> RX | fallback mode FS, SetPacketParams, clear IRQ, SetRx | §13.1.15 | TX_DONE to receiving 0.73-0.85 ms |
| RX -> RX | read, clear IRQ, SetRx again | allowed; needed (upstream's `rx_continuous` lost packets, §35) | RX_DONE to receiving 0.73-0.98 ms |
| RX -> CAD | STDBY_XOSC, SetCad | §13.1.8 only says the CAD returns to STDBY_RC | §42 |
| CAD -> TX | chip is in STDBY_RC, TCXO starts again | §13.1.4 | 1.6 ms SPI + 6.6 ms (§42) |
| CAD busy -> RX | SetRx from STDBY_RC | §13.1.5 | one TCXO start |
| into the duty cycle | SetRxDutyCycle from FS after a packet or a transmit | §13.1.7 describes it from STDBY_RC | same from both: BUSY high 76%, 12 sleeps/s at 20/60 ms, 0x08AC still 0x96 |
| out of the duty cycle | NSS wake, standby, checked, repeated once | §13.1.7 | §35 |
| configuration after a `cad.ceiling` send | CalibrateImage from FS | §13.1.12 asks for STDBY_RC for Calibrate; §13.1.13 names no state | 2.1 ms from FS and STDBY_XOSC, 7.6 ms from STDBY_RC (5.5 ms TCXO start), GetDeviceErrors 0 in all |
| temperature recalibration | STDBY_RC first | §13.1.12 | §37 |

- **Errata:** 15.1 and 15.2 before every transmit, 15.4 with every SetPacketParams; 15.3 concerns implicit headers, not used.
- **Not a fault, left:** RX -> CAD sends SetStandby twice (stop and `sx126x_cad_start()`); an LBT send from rest needs the second.
- **TCXO delay: 5 ms on every SX1262 board since 2026-12-25; 15 boards waited 10 ms.** The 10 came with the XIAO ESP32-S3 port and was copied; no reason is recorded. RadioLib, and so upstream on every
  SX1262 board, uses 5 ms (`setTCXO` default 5000 us). Since §42 a send waits for one start (CAD -> TX), a busy CAD for one on the way back to RX.
  Measured 2026-12-25 with a build that sets the delay at run time, 56 cold starts per step (2 ms and 1 s after switching off), GetDeviceErrors after each:

  | delay set | 10 | 5 | 3 | 2 | 1.5 | 1 | 0.5 | 0.25 ms |
  |---|---|---|---|---|---|---|---|---|
  | XIAO S3 + Wio-SX1262, failed starts | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 18 |
  | RAK4631, failed starts | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 56 |

  A start takes 10.9 ms at 10 and 5.4 ms at 5. Packets XIAO <-> T1000-E with the RAK4631 listening, not overlapping: 160 of 160 at 10 ms and at 5 ms. With overlapping
  sends the losses came in pairs from simultaneous starts, at 1, 2, 5 and 10 ms alike. Room temperature only; the other 13 boards were not measured.

## 46. How far apart two LBT slots must be (2026-12-25)

Two nodes that count from the same reception end collide when the later one's CAD ends before enough of the earlier one's preamble is on air. That distance is
the time from CAD end to preamble plus about two symbols, not the CAD length: CAD end to preamble is 8 ms with a 5 ms TCXO delay and 14 ms with 10 ms (§42, §45), where
`LBT_TURNAROUND_US` allows 3 ms. The 12 ms slot (SF7/62.5) works because the CAD's own 8 ms cover the rest.

Measured with a build that forces the backoff (`t_slot.py`): a T1000-E sends a flood, RAK4631 and XIAO S3 forward it, the later one N ms after the first. "Sent over" = its CAD read clear.

| first sender | +6 | +8 | +10 | +12 (one slot) | +14 | +16 and more |
|---|---|---|---|---|---|---|
| TCXO delay 10 ms (XIAO) | | 8 of 8 | | **33 of 53** | | 0 of 31 |
| TCXO delay 5 ms (XIAO, RAK) | 8 of 8 | 15 of 20 | 9 of 20 | **3 of 32** | 0 of 8 | |
| 5 ms, packet loaded before the CAD | 12 of 12 | 17 of 24 | 11 of 24 | 1 of 24 | | |
| 2 ms, packet loaded before the CAD (RAK) | 5 of 12 | 2 of 12 | 0 of 12 | 0 of 12 | | |

- **So the 10 ms boards also collided one slot apart.** Two of them drawing from 16 slots: same slot 6.3%, neighbouring slot 11.7% x 62%, together 13.5% of shared forwards; with
  5 ms 7.3%.
- **Not done:** loading the packet before the CAD (gains about 1 ms, not visible in the counts; needs the packet parameters restored after every busy); a delay under 5 ms (two TCXO
  types measured, at room temperature); another slot width (a node with 9 ms slots among nodes with 12 ms ones no longer shares their grid and ties more often, not less).
- **Window size, simulated only** (`slotsim.py`: one flood, N forwarders that hear each other, frozen backoff): now `max(16, 2 est + 2)`; share of forwards in a collision / mean wait.

  | N | now | max(16, 4 est + 2) | max(32, 4 est + 2) |
  |---|---|---|---|
  | 2 | 7% / 218 ms | same | 3% / 319 ms |
  | 4 | 19% / 432 ms | same | 10% / 551 ms |
  | 7 | 31% / 712 ms | 22% / 825 ms | 18% / 878 ms |
  | 12 | 33% / 1269 ms | 21% / 1529 ms | 21% / 1529 ms |

  The 2 est + 2 rule is older than the frozen backoff (LLD 02 §35), which makes a wider draw cheaper for one flood. In a whole mesh it does not pay
  (`meshsim.py`: 48 random meshes per case, 200 floods each, several hops, hidden nodes, capture, paired seeds; reach = share of nodes that got a flood):

  | mesh | now: reach, first copy | max(16, 4 est + 2) | max(32, 4 est + 2) | max(8, est + 2) |
  |---|---|---|---|---|
  | sparse, quiet | 88.1%, 2.5 s | +0.6 +-0.3, +0.1 s | +0.5 +-0.3, +0.8 s | -0.3 +-0.3, -0.5 s |
  | dense, quiet | 99.2%, 1.9 s | 0.0 +-0.1, +0.4 s | +0.1 +-0.1, +0.5 s | -0.2 +-0.1, -0.5 s |
  | dense, busy | 97.6%, 8.0 s | 0.0 +-0.2, +4.3 s | 0.0 +-0.2, +8.0 s | -1.0 +-0.3, -4.0 s |
  | wide, busy | 92.9%, 7.7 s | 0.0 +-0.3, +0.9 s | +0.5 +-0.2, +5.7 s | -0.8 +-0.3, -2.6 s |

  A tie costs one copy of a flood that has others; idle slots cost everyone. The busy cases are loaded beyond repeater A (its wait is 1.6 s), so read the direction, not the seconds.
  **Kept as is.** No roof trial: on 2026-12-24 (12 h) no CoreScope observer and neither repeater C (1 packet) nor repeater D (0) heard repeater A directly, and "passed on by the next hop"
  (23% of its forwards) falls with a later copy whether or not it collides. A trial needs a second log from a node that hears it, as repeater B's in §27.
- **Open:** during these runs the XIAO's USB-Serial-JTAG console stopped (host writes time out) while the node went on forwarding and answered over the air. A software reboot did not
  bring it back. Patch 0023 was in the build. Cause unknown.

## 47. The thread that restarts RX runs above the main thread (2026-12-25)

After a transmit the chip is in standby until `lora_tx_wait` runs `startReceive()`. The thread had priority 10, the main thread has 0, so whatever the main
thread was doing came first: a prefs write, a signature check.
- **Change:** `TX_WAIT_THREAD_PRIORITY` is `K_PRIO_COOP(8)` (-8). It waits almost always and runs 1 to 2 ms per transmit.
- **Measured** on dev 1f3607f5, repeater role, temporary `printk` of the time from the calculated end of the transmit (start + airtime) to RX armed, zero-hop adverts
  while the console changed the name (each change writes the prefs: median 156 ms on the RAK4631, 62 ms on the EVK):

  | node | idle | writes, priority 10 | writes, priority -8 |
  |---|---|---|---|
  | RAK4631, SX1262, a write every 0.05 to 0.35 s | 1 to 2 ms | 5 of 24 late by 35 to 192 ms | 25 of 25 within 4 ms |
  | LR2021 EVK (nRF54LM20A), writes without a pause | 1 to 2 ms | 4 of 12 late by 39 to 319 ms | 24 of 24 at 2 ms |
  | T1000-E, LR1110, a write every 0.05 to 0.35 s | 6 to 7 ms | 7 of 24 late by 22 to 231 ms | 25 of 25 within 10 ms |

- **Order against the drivers.** They raise the signal in `lora_radio_op_end()`, after the operation is closed and under the driver's lock, so it does not matter
  that the SX126x DIO1 queue runs at the system work queue's priority (-1) and those of the LR families at -9.
- **Order against the main thread.** A transmit in progress keeps it away from the chip (`_tx_active`). What it can still do is change settings
  (`reconfigure()`). It used to be able to interrupt `finishTx()` halfway, between building a config from the old settings and storing it; now
  only while that waits for SPI.
- **Not covered:** the CPU stops during an erase of the SoC's own flash, and work items on the system work queue are cooperative, so one that does not block goes first.
- **Upstream** has no such thread: RadioLib's wrapper restarts RX from the main loop, with the same delay when the loop is busy.
- Texts between a RAK4631 and a XIAO ESP32-S3 companion with the change: 40 of 40.

## 48. 0x08A3 instead of 0x08B5: the gain follows a strong neighbour (2026-12-28)

`sx126x_apply_heltec_rx_patch()` now writes 0 to the undocumented register 0x08A3 (reset value 0x20) instead of setting
bit 0 of 0x08B5, and the retention list carries it as its third entry. Same option, same boards (§34). MeshCore offers
the same choice as a build option (upstream `24c199e3`, issue 4172); it is ST's fix for the STM32WL. Commit `3ed53cf9`
set both registers for a few hours; a recount showed 0x08B5 adds no decoded packets on top of 0x08A3 (below).

**What the registers do** (undocumented; from measurements). The gain loop is hardware: with the chip's CPU stuck in a
loop, interrupts off, carrier bursts caused the same lockup and the same recovery, and both registers still worked
(96 of 96 trials). 0x08B5 bit 0 stops the jump to minimum gain. 0x08A3 is a 6-bit threshold for how far the level must
move before the gain follows. At 0x20 with 0x08B5 set, the gain mostly stays high next to a strong transmitter and the
channel fills with the receiver's own overload products; at 0 it steps down.

**Measured** with a register-level probe firmware, 869.413 MHz interferer 0.5 and 1 MHz above the wanted channel,
SF7/BW62.5, 24-byte packets, interferer on before the packet or starting in its payload. Decoded, all cases pooled:

| receiver | LNA | 0x08B5 + 0x20 (before) | + 0x08 | + 0x00 | 0x08A3 = 0 alone (now) |
|---|---|---|---|---|---|
| Ikoka Nano (E22-900M30S) | yes | 23 % | 87 % | 89 % | 92 % |
| RAK4631 | no | 61 % | 85 % | 80 % | 83 % |
| XIAO ESP32-S3 | no | 28 % | 79 % | 67 % | 78 % |

RAK3401 1W: 72 to 92 % with the interferer on first, 73 to 83 % starting mid-packet. The signal levels differ per board,
so only compare within a row. In a second run on the two boards without an LNA, 0x00, 0x04, 0x08 and 0x0C were equal
(66 to 70 %, 81 to 83 %); 0x14 and up is worse. 0 was chosen because it is the only value that did not lock up without
0x08B5.

**Alone or with 0x08B5**, recount of the trials with an interferer: RAK3401 101/128 alone, 87/131 both; Ikoka 117/128,
121/136; RAK4631 64/78, 59/71; XIAO 55/74, 46/69. The RAK3401 difference is in the very weakest packets. Alone, the gain
does go to minimum while the interferer is on and comes back within about 80 ms; it did not lock (0 of 84 after 0.6 s
here, 0 of 1,051 in issue 4172).

- **Threshold:** the gain only reacts from about -35 dBm at the chip. Below that the settings are the same.
- **Cost:** none found on a quiet channel at -7 to -9 dB SNR (RAK3401, Ikoka; RAK4631 at -5 dB), or right after a burst.
- **Live, repeater C** (Station G2, LNA and cavity, 18.5 h in 1-min blocks): both against 0x08B5 alone, decoded +5.5 %
  (95 % -5 to +17), failed share -1.5 points (-3.4 to +0.4); 0x08A3 alone, decoded +4.5 % (-6 to +16). No harm; a gain is not proven there.
- **Retention:** on a RAK4631, 0x08A3 = 0 survives warm sleep 10 of 10 times when it is in the retention list and 0 of 10
  when it is not. A write while receiving only acts from the next gain step on, so it is done before RX.
- **The retention list** has one free entry again.
- **Not covered:** STM32WL (LoRa-E5), which has neither register set (§36).
