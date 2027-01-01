<!-- Published copy of the maintainer's working notes for this area; local bench details removed. -->
# LLD 10 — Peripherals & power

Status: **Pass A, 2026-09-25** (awaiting the architect's decisions in §11/§13). Base: `e6d6ece`, upstream `c423dece`.
Sources: a read of board/sensors/clock/power, the upstream mapping and the GPS manager, checked against the code (the bug claims D1-D3 re-read line by line).

## 1. Purpose and scope

Everything between the mesh roles and the node's non-radio hardware:

| Area | Files | Lines |
|---|---|---|
| GPS | `adapters/gps/ZephyrGPSManager.{cpp,h}` | 2574 |
| Board | `adapters/board/ZephyrBoard.{cpp,h}` (battery ADC / fuel gauge, radio LED, reboot / bootloader / OTA, VBUS) | 601 |
| Sensors + telemetry | `adapters/sensors/` (`ZephyrEnvSensors`, `SimpleLPP.h`, `t1000e_analog.c`, `spa06.c`, the `ZephyrSensorManager.h` shim), the three telemetry builders in `app/` | ~1500 + ~300 |
| Clocks + time | `adapters/clock/` (`ZephyrRTCClock`, `ZephyrMillisecondClock`, `ZephyrRTCDiscover`), `helpers/time_sync.h`, the six time-set paths | ~370 |
| Power | `helpers/pm_sleep_guard.h`, `pm_esp32_console.c`, `battery_curve.*` + 8 board curves, the System-OFF path (`helpers/ui/ui_common.c` §"System OFF", auto-shutdown), `main_companion.cpp` autoshutdown/battery-alert/shutdown hook | ~700 |
| Misc board helpers | `led_gate.*`, `buzzer_gate.*`, `boot_info.*`, `reset_ram.h`, `boot_prefs.h`, `fatal_reboot.c`, `qspi_probe.c` | ~700 |
| DT bindings | `dts/bindings/{sensor,rtc,power}/` | 186 |

**Non-scope:** `MeshTimeSync` algorithm (only its time-set call is here), UI rendering of any of this (slice 11; the
System-OFF and auto-shutdown code *lives* in `helpers/ui/` today and is in scope as power logic), the LoRa radio's own
PM, `ZephyrRNG` (entropy was audited and HW-validated; no structural finding).

## 2. Arduino mapping

| ZephCore | Upstream | Similarity |
|---|---|---|
| `ZephyrGPSManager` (C API, own state machine) | `LocationProvider` + `MicroNMEALocationProvider`, GPS half of `EnvironmentSensorManager` | **Low.** No class; nano-degree `int64` API; ZephCore-only duty cycle, repeater time-sync mode, diagnostics |
| `ZephyrEnvSensors` + `ZephyrSensorManager.h` shim | `SensorManager` / `EnvironmentSensorManager` (`querySensors`, settings) | **Low.** No class, no `querySensors`; the CommonCLI sensor-settings callbacks exist but **no role implements them** (`sensor list` → `no custom var` everywhere) |
| `SimpleLPP.h` | external `CayenneLPP` | Same method names (`addVoltage`, `addGPS`, ...) — good |
| `ZephyrBoard` | `MainBoard`, `NRF52Board`, `ESP32Board` | Interface identical except: extra `getBattPercent()` (**no caller**) and `onPacketReceived()`; **not overridden:** `powerOff()`, `getResetReason*`, `getShutdownReason*`, `getBootVoltage()` |
| `ZephyrRTCClock` | `VolatileRTCClock` | Same shape |
| `ZephyrRTCDiscover` | `AutoDiscoverRTCClock` | Same 4 chips. Upstream's clock *is* the chip (read every call, `setCurrentTime` writes it); ours seeds at boot and every caller writes the chip by hand |
| `battery_curve`, `led_gate`, `buzzer_gate`, PM guard, fatal reboot, QSPI probe, boot_info | none | ZephCore-only |

**Visible divergences** (from the survey, verified where marked ✓):

| Topic | Upstream | ZephCore |
|---|---|---|
| `poweroff` / `shutdown` CLI ✓ | `_board->powerOff()` | Missing ("Unknown command"), yet `isUpstreamCompanionCommand` lets it through over the air |
| `get pwrmgt.support/source/bootreason/bootmv` ✓ | present | missing |
| `gps sync` | present | missing (falls into the `gps` status branch) |
| `gps` status text | `on, active\|deactivated, fix\|no fix, N sats` | `on state=... sats=... fix=...s ago lat= lon=` (two copies: `RepeaterMesh.cpp:1575`, `CompanionCLI.h:146`) |
| Server telemetry permissions | guests: battery + MCU temp only; honours the inverse mask `payload[1]`; location to non-guests | guests get env + power monitors; mask ignored; location admin-only |
| Telemetry channels | each env sensor on its own channel from 2, altitude (Bosch), gas (BME680); MCU temp always ch1 | everything on ch1; MCU temp only when no external temp; power monitors from ch2 |
| Companion location | only while GPS active | falls back to `prefs.node_lat/lon` with no GPS |
| `adc.multiplier` | ratio 0..10, key `adc_mult` | mV scale 100..30000, **same key** |
| `gps_interval` | refresh interval of `node_lat` while GPS stays on | power duty cycle (module sleeps) — same key `gps.int` |
| Phone time sync | forward-only | later: step; earlier: slewed at 1/12 (§30, ADR 0013); ignored while GPS time is fresh |

Upstream since 2026-06-20 worth porting: `2a6eabe1` (Bosch sensors at 0x76 **and** 0x77), `73b7367e`/`a92046b0`/
`369016ac`/`aee53a8c` (`powerOff()` + `shutdownPeripherals()` in the board classes), `7982ac7f` (shutdown-reason
strings; the nRF52 boot-voltage lock is a separate decision), `8a418faf` (`isGPSDetected()`; only with a
`SensorManager` class).

## 3. Interfaces

- **GPS (C):** `gps_manager_init`, `gps_enable`, `gps_is_available/enabled`, `gps_set_repeater_mode`,
  `gps_set/get_poll_interval_sec`, `gps_get_position`, `gps_get_last_known_position`, `gps_request_fresh_fix`,
  `gps_has_time_sync`, `gps_get_state_info`, `gps_get_diag_report`, `gps_process_event`,
  `gps_power_off_for_shutdown`; callbacks `enable`, `fix(lat, lon, utc)`, `event`.
- **Sensors (C):** `env_sensors_init/available/read`, `power_sensors_init/available/read`; `struct env_data`,
  `struct power_data` (≤4 channels).
- **Board:** `mesh::MainBoard` via `ZephyrBoard` (§2), plus `rebootToBootloader()`, `clearBootloaderMagic()`.
- **Time:** `RTCClock::setCurrentTime`, `zephcore_rtc_restore/save`, `time_sync_report(source)`.
- **Power:** `ui_prepare_for_system_off()`, `ui_auto_shutdown_check()`, `ui_set_auto_shutdown_mv()`,
  `ui_set_shutdown_hook()`, `zc_pm_block/unblock_sleep()`.

## 4. Execution context

GNSS callbacks run on the **system work queue** (no `MODEM_DEDICATED_WORKQUEUE`). Contract (header): state changes on
the main thread only; SWQ posts `MESH_EVENT_GPS_ACTION`, main runs `gps_process_event()`.

| Entry | Context | Note |
|---|---|---|
| `gnss_data_cb`, `gnss_satellites_cb`, wake/timeout works | SWQ | fix validation (5 good fixes, satellite solutions only, ≥4 sats, (0,0) rejected; §20) |
| companion/server `gps_fix_callback` | SWQ | sets the RTC; companion also writes `prefs.node_lat/lon` (**doubles, non-atomic, raced by main** — D5) |
| `gps_process_event`, `gps_enable`, interval set | main | **also called from the button UI (SWQ) and joystick UI thread** via `ui_mesh_actions.cpp:109/170` — D3 |
| `getBattMilliVolts` | main (telemetry, stats, v-contact alert), UI (battery refresh, auto-shutdown) | ADC API is locked; regulator is refcounted; 10 ms `k_msleep` + 8 samples per call on the caller's thread |
| `env_sensors_read`, `power_sensors_read` | main (telemetry request) | blocking I2C on the mesh thread |
| `ui_auto_shutdown_check` | UI tick | no-op on headless builds; servers have no auto-shutdown at all |
| `zephcore_rtc_save` | main (deferred from GPS via `MESH_EVENT_RTC_SAVE` + `pending_rtc_epoch`), or inline from CLI / app / MeshTimeSync (main) | I2C |

Shared GPS state written from more than one context without protection: `gps_enabled`, `gps_current_state`,
`gps_time_synced`, and a torn 64-bit read of `last_fix_uptime_ms`. All become single-writer once D3 is fixed.

## 5. State machines

**GPS** (states `OFF / STANDBY / ACQUIRING`; flags `gps_enabled`, duty vs always-on, repeater mode, first-fix):

| State | Event | Next | Action |
|---|---|---|---|
| OFF | `gps_enable(true)` | ACQUIRING | sleep lock, UART resume, power on, arm timeout if duty |
| OFF | server boot `gps_set_repeater_mode(true)` | ACQUIRING | **no sleep lock, ignores `prefs.gps_enabled`** (D1, D2) |
| ACQUIRING | 5 good fixes, duty | → STANDBY | fix callback, FIX_DONE → `gps_go_to_standby` |
| ACQUIRING | 5 good fixes, always-on | ACQUIRING | fix callback throttled to the fix timeout |
| ACQUIRING | timeout work | → STANDBY | |
| ACQUIRING / STANDBY | `gps_request_fresh_fix` | ACQUIRING | extend / wake early |
| STANDBY | wake work | → ACQUIRING | |
| any | `gps_enable(false)` | OFF | sleep unlock, cancel works, power off (VRTC kept), UART suspend |

Acquire window: first window `FIRST_FIX_TIMEOUT` (300 s, `gps firstfix` at runtime, §29), on a companion also after
every full power-off; then repeater 5 min, companion `FIX_TIMEOUT` (120 s).

**Low-battery (companion with UI):** 90 s confirm window (3 samples) → shutdown hook (v-contact notice live →
grace work; else flash marker `/lfs/shutdn`) → warn screen → `ui_prepare_for_system_off()` → `sys_poweroff()`.
Independently, the v-contact battery alert (30 s gate, 3 strikes, latched, re-arm at +150 mV) runs from the
companion housekeeping tick.

## 6. Data owned

- GPS: ~30 statics, `gps_mutex`, two delayable works; no heap. Prefs: `gps_enabled`, `gps_interval`,
  `node_lat/lon`, `advert_loc_policy`.
- Board: `_adc_multiplier_override` (prefs `adc_mult`), RX-pulse work.
- Power: `/lfs/shutdn` (1 byte, shutdown reason), prefs `auto_shutdown_mv`, `v_battery_alert_mv`.
- Time: `ZephyrRTCClock::epoch_offset`; hardware RTC chip.

## 7. Configuration

Kconfig: `ZEPHCORE_GPS_{POLL_INTERVAL,FIX_TIMEOUT,FIRST_FIX_TIMEOUT}_SEC`, `ZEPHCORE_REPEATER_GPS_INTERVAL_SEC`
(172800), `ZEPHCORE_GPS_{NAV_MODE,SAT_DIAG,NMEA_DUMP}`, `ZEPHCORE_VBAT_MV_MULTIPLIER`,
`ZEPHCORE_AUTO_SHUTDOWN_MILLIVOLTS`, `ZEPHCORE_RTC_AUTODISCOVER`, `ZEPHCORE_PM_{BOOT_AWAKE_MS,CONSOLE_UART_NUM}`,
`ZEPHCORE_BOARD_NAME`, plus the driver-side `GNSS_LUATOS_AIR530Z_NAV_MODE` (patch 0005), which duplicates
`ZEPHCORE_GPS_NAV_MODE` and is set only by `repeater.conf` (**room servers on Air530Z boards stay in automotive mode**).

DT: aliases `gps-enable`, `gps-vrtc-enable`, `gps-reset`, `gps-resetb`, `gps-sleep-int`, `gps-rtc-int`,
`lora-tx-led`; chosen `zephcore,gps-power`, `zephcore,gps-backup-pmu`; `zephyr,user { io-channels,
vbat-mv-multiplier }`, `vbat_enable`; compat `zephcore,poweroff-gpios`, `zephcore,rtc-i2c`, `seeed,t1000e-analog`,
`goertek,spa06`, `x-powers,axp2101-fuel-gauge`.

The GPS interval is clamped four ways: manager and CLI 0 or 10..604800; companion custom var 1..86400 (stores 5 while
the manager applies 10); `NodePrefs` sanitize turns >1 year into **0, commented "off" but meaning always-on**.

## 8. Dependencies

In: roles (`CompanionMesh`, `RepeaterMesh`, `RoomServerMesh`), both main files, `CommonCLI` (includes GPS, board,
RTC-discover, UI headers — Phase 0 fan-out), `LoRaRadio` (MCU temperature, TX/RX LED hooks), UI (System OFF, battery,
GPS toggles). Out: Zephyr GNSS / sensor / ADC / regulator / fuel-gauge / PM / poweroff; `ZephyrDataStore` (shutdown
marker).

## 9. Invariants

1. **The wall clock never goes back** except at `clkreboot`; an earlier time from any source is slewed (§30, ADR 0013).
2. CASIC GPS modules are never put to sleep over UART; GPIO power only.
3. Every `zc_pm_block_sleep()` has exactly one matching unblock (violated today, D2).
4. GPS state changes run on the main thread (violated today, D3).
5. System OFF: loads off first, LoRa held in reset, button released before SENSE is armed, power latch last.
6. Telemetry reads position from RAM, never flash.
7. Radio LED: TX owns the pin while lit; an RX pulse never clears a TX-held LED.

## 10. Known debt (found in this pass)

| # | Defect | Evidence | Scenario |
|---|---|---|---|
| **D1** | Server `gps off` is lost on reboot | `boot_prefs.h:39-41` → `gps_set_repeater_mode(true)` sets `gps_enabled = true` (`ZephyrGPSManager.cpp:1970`) without reading `prefs.gps_enabled`; the CLI persists 0 (`CommonCLI.cpp:600`) | A solar repeater with GPS off powers it for 5 min after every reboot and then every 48 h |
| **D2** | Sleep lock unbalanced on light-sleep repeaters | repeater mode bypasses `gps_enable`, so no `zc_pm_block_sleep()`; `gps_enable(false)` still unblocks (2042) | `CONFIG_PM` ESP32 repeaters: the boot time-sync window runs with light sleep allowed (NMEA dropped); `gps off` releases LoRa TX's or the console's lock |
| **D3** | GPS state machine driven off the main thread | `ui_mesh_actions.cpp:109-118,170-180` call `gps_enable` / `gps_set_poll_interval_sec` from the button UI (SWQ) and joystick thread | A toggle racing a WAKE on main leaves `gps_enabled = false` with the module powered until the next toggle; with diag armed, ~3.8 s of sleeps on SWQ stall NMEA |
| D4 | GNSS API config error hidden, never retried; configure runs even when init failed | `ZephyrGPSManager.cpp:982-986`, `1904-1912` | A dead Air530Z at boot: `get gps diag` says "never-run"; `modem_chat` is driven on a failed device |
| D5 | Companion fix callback writes `prefs.node_lat/lon` (doubles) from SWQ | `main_companion.cpp:896-899` | torn coordinates in an advert or a prefs save |
| D6 | Duplicate fix callbacks after FIX_DONE; the STANDBY countdown is wrong after an interval change | `ZephyrGPSManager.cpp:309-330`, `2144` | second RTC set per cycle; "next=" under-reports |
| D7 | `NodePrefs` interval sanitize writes 0 (= always-on) for "off" | `NodePrefs.h:374` | a corrupt interval pins the GPS on |
| D8 | Observer never initialises the GPS manager, so the module stays powered and the UART armed | `app/main_observer.cpp` | observer on a GPS board draws the GPS current forever |
| D9 | `clkreboot` does not reach the hardware RTC | `CommonCLI.cpp:431` sets the clock without `zephcore_rtc_save` | on an RTC board the old time comes back after the reboot, so the command does nothing (upstream writes the chip) |
| D10 | Four `sys_poweroff()` sites, none reachable from `MainBoard::powerOff()` | `ui_common.c:522,631`, `ui-button/ui_task.c:544`, `joystick_ui_task.cpp:1574` | no CLI power-off; headless builds cannot power off at all |
| D11 | Three telemetry builders, two identical, with different permission and temperature rules | `CompanionMesh.cpp:1178`, `RepeaterMesh.cpp:415-497` = `RoomServerMesh.cpp:224-300` | same node reports differently per role |
| D12 | The GPS-fix / RTC-save glue is duplicated in both mains | `main_companion.cpp:~870-905,439`, `server_main_common.cpp:~405-430,603` | |
| D13 | Dead: `gps_get_diag`, `zephcore_boot_reset_cause`, `MainBoard::getBattPercent` (+ override), m8/f9p/lcx6g/lc76g driver branches (no board), `gps_state_info.sats_*` readers, empty untracked `helpers/battery/` | linked-symbol check on the post9c matrix + survey | |
| D14 | nRF UART diagnostics hard-code `NRF_UARTE0`; RAK4631's GNSS is on uart1 | `ZephyrGPSManager.cpp:1690,1809` | 2 s wasted at boot, another peripheral's ERRORSRC cleared |
| D15 | Stale comments (GPS 262, 984, 1019-1024, 2004-2006, "48h" hard-coded; `getMCUTemperature` says nRF52840 only; collapsed `GPS_LOG_PIN` macro at 1737) | survey §6 | |

## 11. Simplification candidates

| # | Change | Effect | Risk / proof | Arduino |
|---|---|---|---|---|
| **S10-01** | **Fix D1+D2:** boot applies GPS prefs like upstream's `applyGpsPrefs()`: `gps_set_repeater_mode()` only sets the mode and interval; the power-up goes through `gps_enable(prefs.gps_enabled)`, so the sleep lock pairs. Companion keeps `gps_ensure_power_state`. | Bug fix. `gps off` survives reboot on servers. | Bench: repeater `gps off` → reboot → `gps` says off; with `CONFIG_PM` build, lock count stays ≥0 (log). | converges |
| **S10-02** | **Fix D3+D5+D12:** one GPS glue module (`app/GpsGlue.cpp`, shared by companion and server mains): UI toggles post an action and the main thread applies it; the fix callback stores the fix in a small locked slot and posts one event; main sets the RTC, the companion's `node_lat/lon` and saves the RTC. Removes the duplicated callbacks and `pending_rtc_epoch` from both mains. | All GPS state on main (invariant 4); −~80 lines. | Bench: joystick/button GPS toggle, fix → clock + position, companion + repeater. | none |
| **S10-03** | **Clock owns persistence:** `ZephyrRTCClock::setCurrentTime()` also schedules a coalesced hardware-RTC write (work item, off the caller's thread) — what upstream's `AutoDiscoverRTCClock` does by writing the chip. The six callers drop `zephcore_rtc_save()`; they keep `time_sync_report(source)`. Fixes D9. | Callers read like upstream; −~15 lines; `clkreboot` works on RTC boards. | Bench on an RTC board (T1000-E? if none: build-only + a host test of the coalescing). `BaseChatMesh`'s clock bump now persists too (harmless: the RTC is not flash). | converges |
| **S10-04** | **One power-off path, upstream-shaped:** `ZephyrBoard::powerOff()` = `ui_prepare_for_system_off()` + `sys_poweroff()` (the prepare step moves out of `ui/` into a board/power file; UI keeps only the warn screen). All four sites call it. Add `poweroff` / `shutdown` to `CommonCLI` as upstream (deferred like reboot, so the reply leaves first). | D10 fixed; CLI parity; headless builds can power off. | Bench: `poweroff` over USB CLI on the Wio / T1000-E; button wake. The upstream-only shutdown-reason code `'U'` is written first. | converges |
| **S10-05** | **pwrmgt parity:** `ZephyrBoard` implements `getResetReason/String` (from `boot_info`), `getShutdownReason/String` (from the `/lfs/shutdn` marker), `getBootVoltage` (battery at boot); `CommonCLI` adds `get pwrmgt.support/source/bootreason/bootmv`. Delete the dead `zephcore_boot_reset_cause`. | Upstream CLI works; boot cause visible remotely. | CLI golden additions; bench on nRF and ESP32. | converges |
| S10-06 | **Production crash record:** `fatal_reboot.c` stores `{reason, pc, lr, thread}` in `__noinit` RAM before rebooting; `getResetReasonString` / `get pwrmgt.bootreason` shows it once. The trick that found this week's Doom and `get mem` crashes, made permanent. | Field crashes become diagnosable without a probe. | Bench: `k_oops` via a debug hook; ~40 lines, 16 B RAM. | none (surfaces through upstream's string) |
| **S10-07** | **One telemetry builder in `SensorManager` shape:** `ZephyrSensorManager : SensorManager` (upstream `SensorManager.h`, verbatim Shared) with `begin()`, `querySensors(perms, SimpleLPP&)`, `node_lat/lon/altitude`, the `gps` setting (so `sensor list/get/set` work), `isGPSDetected()`. All three roles call `addVoltage(ch1)` then `sensors.querySensors(...)`, as upstream's `MyMesh`. `CommonCLI` takes `SensorManager*` like upstream and the sensor-settings callbacks go. Behaviour kept as today at this step (proof: LPP bytes equal per role, host test). | D11 (structure); −~150 lines; `sensor` CLI starts working. | Host test pins today's LPP bytes per role before the move. | converges |
| S10-08 | **Telemetry behaviour to upstream** (after S10-07; architect choice per item, §13 Q1): (a) servers: guests get battery + MCU temp only, honour the inverse mask, location to non-guests with permission; (b) MCU temperature always on ch1, never hidden by an external sensor (**decided by the architect 2026-09-25**; upstream companion `MyMesh.cpp:672,1690`, repeater `:253` add it unconditionally after `querySensors()`, whose sensors sit on ch2+); (c) env sensors on their own channels from 2, altitude for Bosch parts; board-local analog (T1000-E) stays on ch1 as upstream's own T1000 variant; (d) companion location only while GPS is active. | Same telemetry as a stock node. | Visible to apps and dashboards (channels move). | converges |
| S10-09 | **GPS manager restructure (no behaviour change):** split along its seams into `gps_power.c` / `gps_module_cfg.cpp` / `gps_sched.cpp` / `gps_data.cpp`; `gps_enable(true)` reuses `gps_start_acquiring()`; one off-levels routine for standby and shutdown; one `post_action()`; `validate_fix()` extracted; `timeutil_timegm()` replaces the hand date math; the two "runtime" timeouts become const; dead branches and fields removed (D13); stale comments fixed (D15); D14 from DT. | 2431 → ~2000 lines in four files, largest function <100 lines. | Pure refactor; 10-build matrix; bench fix on T1000-E (LR1110 + AG3335) and Wio (Air530Z?). | none |
| S10-10 | **GPS small fixes:** D4 (skip configure after a failed init; report the API error), D6, D7 + one `gps_clamp_interval()` used by CLI, custom var, UI and sanitize; D8 (observer powers the GPS down); one nav-mode knob (driver Kconfig derived from `ZEPHCORE_GPS_NAV_MODE`, so room servers get stationary mode too). | Bug fixes. | Bench where possible; observer build. | none |
| S10-11 | **GPS CLI to upstream:** `gps` prints upstream's `on, active, fix, N sats` / `off`; the ZephCore detail stays in `get gps diag` (one copy instead of two); add `gps sync` (fresh fix + time sync). | CLI parity; one status formatter. | Visible: scripts reading `gps` output change. `CLI_commands.md` updated. | converges |
| S10-12 | **Battery sampled once:** `ZephyrBoard` caches the last reading (≤10 s old) for every caller (UI, telemetry, stats, alert, auto-shutdown); delete the unused `getBattPercent()` from the Shared `MeshCore.h`. | One ADC burst per 10 s instead of per request; −1 fence in a Shared file. | Behaviour: readings up to 10 s old. | converges (fence removed) |
| S10-13 | *(decision, recommend later)* Move low-battery policy (auto-shutdown + v-contact alert + `autoshutdown` CLI) out of `ui_common.c` / `main_companion.cpp` into one `helpers/PowerPolicy`, running on the housekeeping tick for every role that has a battery. | Headless companions and servers get auto-shutdown. | Behaviour change for servers; overlaps slice 11. Recommend: do the move in slice 11 with the UI split; decide here whether servers should auto-shutdown at all (upstream: only nRF52 boot-voltage lock). | diverges for servers |
| S10-14 | *(decision, recommend no)* Port upstream's `LocationProvider` class over the C GPS manager. | Diffable against upstream. | Our GPS behaviour (duty cycle, repeater mode) has no upstream counterpart; `SensorManager::getLocationProvider()` can return `nullptr` like upstream boards without GPS. Revisit if upstream grows more GPS features. | — |
| S10-15 | Port `2a6eabe1`: Bosch sensors probed at 0x76 **and** 0x77 (a `bme280_alt@77` node, as `spa06_alt`); resolve the clash with `bmp388@77`. | More sensors found. | Build-only unless a sensor is on the bench. | converges |

Order: S10-01 → S10-02 → S10-03 → S10-04/05/06 → S10-07 (host test first) → S10-08 → S10-09 → S10-10/11/12. S10-15 any time.

## 12. Verification plan

- 10-build matrix after each change set; refactor-only steps (S10-07 step 1, S10-09) proven by unchanged LPP bytes
  (host test) and unchanged behaviour on the bench, not image hashes (code moves).
- Host tests: LPP golden bytes per role and permission set (S10-07/08); RTC write coalescing (S10-03);
  `gps_clamp_interval` (S10-10).
- Bench:
  - T1000-E: GPS fix → clock, duty cycle, `poweroff` + button wake, `get pwrmgt.*`, telemetry request from the Wio.
  - Wio (daily driver, only with the architect's OK): joystick GPS toggle and power-off.
  - XIAO S3: `get pwrmgt.*` on ESP32.
  - Repeater role (T1000-E key export/import): `gps off` → reboot.
- CLI goldens regenerated for the new commands; `docs/CLI_commands.md` updated (S10-04/05/11).

## 12a. Decisions (architect, 2026-09-25)

- Approved: S10-01..12 and S10-15 (all four groups). S10-08: (a), (b), (c) per-sensor channels, (d).
- S10-03 confirmed: every valid time set on every role goes to the hardware RTC when the board has one; only
  `clkreboot` resets it (writes the reset time to the chip too, as upstream).
- S10-13: move the low-battery policy with slice 11; servers keep no auto-shutdown.
- S10-14: not taken.

## 13. Open questions for the architect (answered in §12a)

1. **S10-08 telemetry behaviour:** (b) is decided (always report MCU temperature). Take (a), (c), (d)? (c) moves
   env-sensor channels, which existing dashboards would notice; (a) is privacy, (d) parity. Note (b) and (c) go
   together: an external temperature must leave ch1 for both temperatures to be distinguishable (two LPP temperature
   entries on one channel collide in most decoders).
2. **S10-13:** should repeaters and room servers get low-battery auto-shutdown (ZephCore-only), and should the
   power-policy move happen now or with slice 11?
3. **Divergences to keep and document:** `adc.multiplier` units under upstream's key, `gps_interval` as duty cycle,
   phone time ignored while GPS time is fresh, boot-seeded RTC. Recommend keeping all four; changing either key's
   meaning would silently re-scale deployed prefs.

## 14. Pass B log (2026-09-25)

Further decisions during Pass B (architect): S10-01 GPS pref, **one-time upgrade to on** (a server prefs.json
without `zc.gps_set`, or a legacy binary file, gets `gps_enabled = 1` once; fresh servers default on). CayenneLPP:
**better than upstream where it is free**, so the compat encoder rounds to nearest (3850 mV reads 3.85 V; the
library truncates to 3.84).

| # | Done | Notes |
|---|---|---|
| S10-01 | `gps_set_repeater_mode()` sets the mode only; `apply_boot_prefs()` applies `gps_enabled` (enable, or power off). `zc.gps_set` marker (NodePrefs `gps_enabled_set`, server tree only). Sleep lock follows the awake phase (`gps_hold_sleep_lock`, tracked). New `gps_module_power()`: **found on the way**, `gps off` and boot-off did nothing on boards whose GPS has no power line (RAK4631, RAK3401 1W, Station G2), since only the duty-cycle standby sent the UART sleep commands. | UNIT-PJSON-008 |
| S10-02 | Fixes are snapshotted in the GNSS callback and delivered on main by `gps_process_event()` (`GPS_ACTION_FIX`, UTC aged by the queue delay); both mains' fix callbacks run on main; `pending_rtc_epoch`, `request_rtc_save`, `MESH_EVENT_RTC_SAVE` gone (BIT(6) free). UI GPS toggle / duty applied in the mesh-thread handler. Duplicate fix delivery after FIX_DONE fixed (D6/B-7). `gps_get_utc_time()` uses `timeutil_timegm()` (G-07). | No separate glue module was needed once fixes arrive on main. |
| S10-03 | `ZephyrRTCClock::setCurrentTime()` writes the RTC chip through a coalesced work item; `seedCurrentTime()` for the boot restore. Callers dropped `zephcore_rtc_save()`. | `clkreboot` now resets the chip too (D9). Timesync test stub models it. |
| S10-04 | `adapters/board/zephyr_poweroff.{c,h}`: `zephcore_power_off()` (UI hook `ui_before_power_off()`, weak); four `sys_poweroff()` sites and `ZephyrBoard::powerOff()` use it. `poweroff`/`shutdown` CLI (deferred like reboot, reply `OK - powering off`). **Found on the way:** the sensor/buzzer rail shutdown was a companion-only weak hook, so servers left those rails on at power-off; now common. | |
| S10-05 | `getResetReason/String`, `getShutdownReason/String`, `getBootVoltage`; `get pwrmgt.support/source/bootreason/bootmv`. Shutdown marker moved out of `ZephyrDataStore` into `zephyr_poweroff.c` (upstream codes 'L'/'U', legacy 1 read as 'L'); servers now take and log it too. `zephcore_boot_reset_cause()` no longer dead. | Companion low-battery marker still written only when the notice could not be delivered live (else a duplicate v-contact notice at next boot), so pwrmgt shows `None` after a delivered one. |
| S10-06 | `fatal_reboot.c`: `__noinit` record {reason, pc, lr, thread} + magic + check, taken once at POST_KERNEL, logged, shown in `get pwrmgt.bootreason`. ARM and RISC-V pc/lr; Xtensa reason + thread. | ESP32: MCUboot may reuse the RAM; the check rejects it. |
| S10-07 | `helpers/SensorManager.h` (upstream verbatim, Shared, one fence), `helpers/compat/CayenneLPP.h` (upstream API, rounded), `adapters/sensors/ZephyrSensorManager.{h,cpp}` (global `sensors`, as upstream's target.cpp), `ZephyrEnvSensors` rebuilt as a probe-ordered device list + per-device read (merged view kept for the button UI page). All three roles build telemetry as upstream's `MyMesh`; `CommonCLI` takes `SensorManager&` and the six sensor/GPS callbacks are gone; `sensor list/get/set` now work (`gps`). `SimpleLPP.h` deleted. | UNIT-LPP-001..004 |
| S10-08 | (a) servers: guests base only, inverse mask honoured, location to any non-guest; (b) MCU temp always ch1; (c) each sensor its own channel from 2, altitude for BME280/BME680/BMP280, INA3221 a channel per input; T1000-E analog on ch1; (d) location only with the GPS on and a fix. | Behaviour change: dashboards see env channels move. Not taken: BME680 gas (upstream sends it as a generic sensor). |
| S10-09 | Split: `ZephyrGPSManager.cpp` 2460 → 1110, `gps_power.cpp` 620, `gps_module_cfg.cpp` 700, `gps_internal.h`. Dead: m8/f9p/lcx6g branches, `gps_get_diag()`, `gps_state_info.sats_*`; `gps_sat_tally()` shared by the report (G-14). Timeouts const (G-11). Stale comments; `GPS_LOG_PIN` continuations restored (lost to a shell `\` collapse, the same failure that bit this pass twice). | **Not done: G-03** (one off-levels routine): standby leaves the GPS sleep pin asserted, shutdown de-asserts it; merging changes standby, unprovable without current measurements. |
| S10-10 | D4 (configure only after a good init; API error recorded), D6 (countdown), D7 + `clampGpsInterval()` in NodePrefs.h used by CLI, custom var, manager, sanitize (a corrupt interval clamps to a week, not to always-on), D8 `gps_park()` for the observer, D14 GNSS UARTE from DT, one nav-mode knob (`GNSS_LUATOS_AIR530Z_NAV_MODE` defaults from `ZEPHCORE_GPS_NAV_MODE`; room servers on Air530Z boards now stationary: Wio room build shows 1, was 3). | UNIT-PREFS-010 |
| S10-11 | `gps` in upstream's form (`standby` for upstream's `deactivated`), `get gps` for the detail (one copy), `gps sync`. Docs updated. | |
| S10-12 | Battery cached 10 s under a mutex, invalidated by `set adc.multiplier`. `getBattPercent()` out of the Shared `MeshCore.h`, kept as a plain `ZephyrBoard` method. **Found:** both UIs show a linear 3.0-4.2 V percentage; the 8 per-board discharge curves and the fuel gauge's SoC never reach a screen. For slice 11. | |
| S10-15 | `bme280_alt: bme280@77` beside `bmp388@77` (chip-ID checks decide; no dtc warning), probed. | |
| extra | `ZephyrBoard` fuel gauge on the non-deprecated API (`*_UV`, `*_PCT`): 4 warnings gone on T-Beam. | |

Also found and fixed while wiring: the companion's self-telemetry and v-contact buffers were sized from
`POWER_MAX_CHANNELS`; now `MAX_PACKET_PAYLOAD`.

Process slip (reported to the architect): a `git rm --cached` staged a deletion while removing `SimpleLPP.h`;
undone with `git restore --staged`, index verified empty.

### Verification (2026-09-25)

- Build matrix `post10b`: 10/10; warnings equal or one fewer (the four `repeater.conf` builds and LoRa-E5: the
  dropped Kconfig assignment); RAM +0.4-0.7 KB (servers: upstream's `telemetry` member). Extra builds: T-Beam
  (regulator + backup PMU), Heltec V4 (reset line), Heltec T1, Wio room server (nav mode 1, was 3), XIAO S3.
  `pm_esp32_console.c` and the fuel gauge moved off deprecated APIs.
- Host tests: 111/111 (new UNIT-PJSON-008, UNIT-LPP-001..004, UNIT-PREFS-010).
- T1000-E companion: telemetry ch1 battery 4.22 V (rounded), luminosity, thermistor + MCU temperature (two ch1
  temperatures, as upstream's T1000 variant); `sensor list` `gps=0`; `get pwrmgt.*` all four; `poweroff` → off USB
  → button → `Reset: LOWPOWER; Shutdown: User Request`, GPS pref kept; by a window: fix at 200 s set the clock via
  the main-thread fix path, then standby; telemetry carried the position; `gps sync` woke it.
- T1000-E repeater (key exported/imported, identical to slice 9's): fresh prefs GPS on, 48 h duty; `gps off` →
  reboot → off (D1). Restored to companion <node id> / <node id> / 869.413 / 2 dBm.
- XIAO S3: WiFi rejoined (its LAN address); `Can't find GPS`; pwrmgt `unsupported` as upstream; reset cause
  `Unknown` (hwinfo gives none on ESP32; follow-up: esp_reset_reason()).
- Wio (daily driver): CLI golden vs slice 9 final: 1/150 differences, `sensor list` (intended); settings intact;
  telemetry without the position while GPS is off (S10-08d).
- Not bench-tested: joystick/button GPS toggle and UI power-off paths (need hands on the Wio), the ESP32 light-sleep
  lock (no ESP32 GPS repeater on the bench), the crash record (needs a fault; checked by build).

## 15. Close-out (2026-09-26)

- **G-03 done without a current measurement, because it needed none.** Upstream settles the one open question:
  T1000-E `sleep_gps()` and `stop_gps()` both leave `GPS_SLEEP_INT` HIGH, only `powerOff()` drives it LOW. Our
  two sequences already matched that, so they are merged into `gps_drive_off_levels(keep_vrtc, system_off)` with
  the sleep line as the one explicit difference. Behaviour kept, except System OFF now asserts reset before
  cutting GPS_EN (the runtime order). Every line is configured, not set, so a boot with GPS off needs no
  configure-on-first-use branches. HW: T1000-E off/on twice, NMEA resumes each time (rx counter climbing ~2/s);
  Wio (only `gps-enable`, so the same level as before): off/on, 598 NMEA sentences and a module reply during a
  6-minute search at the window, but 0 satellites and no fix (sky view, not power).
- **ESP32 reset cause** (`Unknown`): `esp_reset_reason()` was initialised all along; Zephyr's hwinfo driver maps
  `ESP_RST_USB` (esptool's USB-Serial-JTAG reset, i.e. every flash), JTAG, power glitch, CPU lockup and eFuse to 0.
  `boot_info.c` maps them itself. HW (XIAO S3): `DEBUG` after esptool, `SOFTWARE` after `reboot`.

## 16. GPS standby depth, clock-chip identification (1.17.7)

**Standby depth follows the interval, not the board.** A module that keeps its state (AG3335 backup sleep, the
L76K standby pin, VRTC) draws all the time; a cold start costs a few minutes of acquisition. So up to
`prefs.gps_standby_max` (`set gps standby`, default 3600 s) the state-keeping off is used, and past it the full
power-off, as for `gps off`. `gps_enter_standby()` takes that decision from the wake interval alone and
`gps_power_control(on, keep_vrtc)` turns it into what the board's pins can do; where they give one off state only (a
bare supply switch, a bare standby pin, the UART sleep commands) both sides of the limit are that state. The acquire
window follows the same rule: a wake from a full power-off is a cold start and gets the first-fix window every time.
Measured on a T1000-E: a fix after a minute in backup sleep ~9 s against ~77 s; SenseCAP Solar in marginal reception
5 of 6 wakes against 2 of 6.

**Clock chips are identified by the bits the data sheet fixes at zero** (PR #99, `adapters/clock/ZephyrRTCDiscover.c`).
The address alone proves nothing: an IMU or an EEPROM can sit at 0x68/0x51/0x52. Rules, in `rtc_identify()`:
- a first read that fails means nothing is there; a first read of all 0xFF is an erased EEPROM, though a real RTC can
  power up that way, so the candidate is skipped for now (and probed once more on the first save of that boot);
- otherwise a device is ruled out only when two reads each rule it out: a bit set that the descriptor's zero-mask
  says is 0, or seconds/minutes/date/month out of range while the power-loss flag does not read as set (an unreadable
  flag counts as not set, so it cannot vouch for the fields), or, on the second read, all 0xFF. A failed second read
  never rules a device out;
- a time is taken only from a clean read whose fields, hours and year are each in range (12-hour hours are not
  decoded; an RV-3028 is switched to 24-hour mode first, see below), with year >= 2025 and the power-loss flag clear. The first chip found, valid time or not, is the
  write-back target. Before this, a chip another firmware had left in 12-hour mode or with a year out of range was
  treated as "not a clock" for good, and an erased memory chip could pass.

**RV-3028 backup switchover is stored in the EEPROM** (PR #98, RAK12002 on the RAK4631). The data-sheet steps the
code follows: the EEPROM is only touched with automatic refresh held off (4.6.7) and backup switchover disabled in RAM
(3.15.6: BSM 00 for any EEPROM read or write); each byte is compared against the EEPROM itself (4.6.6) and written only
if it differs (4.6.5); a closing Refresh (4.6.4) reloads RAM from the EEPROM, switching back to the stored BSM. A
devicetree triplet outside 35h-37h, masking an unimplemented bit, or repeating a register is ignored, so a mistake
there cannot write on every boot. Sequence at boot: after the power-on refresh (up to ~66 ms) the time is read with
the backup switch flag (BSF) cleared before and checked after, and not taken if the read failed or BSF was set; a chip
adopted on a read that identified it, with BSF clear, has its config stored at once. Measured on a RAK4631: ~14 ms
when nothing is written, 52 ms for two bytes, then up to 2 ms for DSM to react (4.2.2). If the store fails, the config
is set in RAM, which lasts until the chip's next refresh from EEPROM (daily while EERD is clear), and only once EEbusy
reads 0; otherwise switchover stays as the store left it. A failed or skipped store is retried on the system work
queue every 10 minutes, at most 3 times, each retry identifying the chip again first.
Saving the time on such a chip: BSF cleared before and checked after, year 00h written first and the real year last,
so a write cut by a power loss reads at boot as "time not yet set". An unconfirmed write is repeated every 5 s on the
system work queue with the time run on, until one is confirmed, a newer save replaces it, or 12 repeats have failed.
`zephcore_rtc_save()` must be called from the system work queue: the repeat shares state with it.

**The weekday is written in each chip's encoding** (PR #101). `rtc_time_block()` wrote the weekday as 0-6 (Sunday 0)
for every chip. The RX8130CE's WEEK register (13h) is one-hot (Epson ETM50E-10, 14.1.2, Table 15: Sunday 01h to
Saturday 40h, at most one bit set), so each sync wrote Sunday as no day, Monday as Sunday, and Wednesday, Friday and
Saturday as two days at once. ZephCore never reads the weekday back, so its time and date were unaffected. The
descriptor property `weekday-one-hot` is set on the RX8130CE node in `rtc-i2c.dtsi` (the commit names the YSN8900
with it), and
the block then carries `BIT(dow)`, the encoding of Zephyr's `rtc_rx8130ce.c`. The DS3231, PCF8563 and RV-3028 keep
0-6, as Zephyr's drivers for them write it.

**A time outside 2000-2099 is not written** (PR #105, 2026-10-07). The year goes to the chip as two BCD digits with
no century (`y % 100`), so a time before 2000, accepted by a node whose clock had no time yet, was stored as a year
late in the century and came back at the next boot above the 2025 restore floor: `time 900000000` (1998) was restored
as 2098. `rtc_time_block()` now returns false outside the range; `zephcore_rtc_save()` logs
`time outside 2000-2099 not written` and writes nothing, on every chip, so the chip keeps the time it has, and
`rv3028_save_retry_fn()` stops when its run-on time leaves the range. Zephyr and MeshCore take the same write range.
Their A0h year mark for the RV-3028 is not taken: the 2025 floor already rejects the year 00h a cut write leaves, and
a mark left by either reads here as a non-BCD year, so it gives no time.

**An RV-3028 in 12-hour mode is switched to 24-hour mode at boot** (PR #106, 2026-10-08). Since PR #99 a chip another
firmware left in 12-hour mode is accepted as the clock, but the hours were still masked with 3Fh and read as 24-hour:
12 AM (`12h`) was restored as 12:xx, 1-3 PM (`21h`-`23h`) as 21:xx-23:xx, and 4 PM to 12 PM gave no time. A time 8
or 12 hours ahead matters more than no time, because the app and CLI time sets are forward-only. The descriptor property `twelve-hour-bit = [register mask]` names the mode bit
(`[10 02]`, Control 2 `12_24`, on the RV-3028 nodes in `rtc-i2c.dtsi` and the RAK4631 overlay). `rtc_probe()` calls
`rtc_clear_12h()` only on a clean identification (`RTC_FOUND`), as the EEPROM config path requires, so nothing is
written to a device that was not identified: it reads the register, and if the bit is set writes it back cleared and
reads the time block again; the chip converts its Hours register itself (measured by the PR on a RAK12002: `29h`,
`12h`, `32h` read back as `21h`, `00h`, `12h`). If the register cannot be read or reads FFh, or the write or the
re-read fails, the verdict becomes `RTC_FOUND_GARBLED` and no time is taken at that boot; on a node with
`rv3028-eeprom-config` the config store then waits for its 10-minute retry. The write path is unchanged, as upstream
MeshCore, which calls `set24HourMode()` at start. Left open: after a failed clear, a sync writes 24-hour hours to a
chip still in 12-hour mode, and a later boot whose clear succeeds converts them as 12-hour ones (it needs a refused
write to Control 2 right after a clean identification). The DS3231 and DS1307 keep their mode bit inside the hours
byte (bit 6), their zero-mask allows it, and their 12-hour hours are still read as 24-hour: not covered by this change.

## 17. Design notes (moved out of code comments, 2026-10-06)

### GPS power (`adapters/gps/gps_power.cpp`)

**Module power is ours, not the driver's.** The module is switched by GPIO or regulator; GNSS driver PM is not used
for it, because driver PM can hang in `modem_pipe_close()` / `modem_chat_run_script()`. The GNSS driver's modem pipe
stays open throughout. `CONFIG_PM_DEVICE` is on globally but nothing suspends automatically (system-managed suspend
is compiled only under `CONFIG_PM`, off everywhere). The manager makes exactly two kinds of PM call, both on the main
thread: a one-time RESUME of the GNSS device at boot (`gnss-nmea-generic` inits suspended under `CONFIG_PM_DEVICE` and
never opens its pipe otherwise; PM-less drivers such as `luatos,air530z` return `-ENOSYS`), and suspend/resume of the
GNSS UARTE around standby/off. The old "PM broke GPS" deadlock was `modem_chat_run_script()` reached from the system
work queue through driver PM hooks; the air530z driver is PM-less now.

**What each board's pins mean.**
- Wio Tracker L1 (L76K): P1.09 is the module's WAKEUP pin, not a supply switch. Per the L76K hardware design it is a
  digital input, active low with an internal pull-up, that enters or exits Standby: RF off, core and I/O domain
  powered, so ephemeris, almanac and RTC survive and every wake is a warm start. Backup mode, the deeper state, needs
  VCC cut while V_BCKP holds the RTC domain; the board has no VCC switch, so Standby is the floor. It is declared as
  `gps-enable` because it is the board's only control.
- A board with both a supply switch (`gps-enable`) and the standby pin (`gps-wakeup`): standby uses the pin and keeps
  the supply (hot start); a full off (`gps off`, a standby past the limit, boot with GPS disabled, System OFF) cuts the
  supply, since Standby still draws.
- T1000-E, MeshTracker X1 (AG3335): RTC backup sleep (`$PAIR650,0`), then GPS_EN de-asserted with VRTC kept; a
  GPS_RTC_INT pulse wakes it. Pins: P1.11 GPS_EN, P0.8 GPS_VRTC_EN, P1.15 GPS_RESET, P1.12 GPS_SLEEP_INT.

**The GPIO helpers are unconditional and lazy.** They are not gated by `HAS_GNSS` because
`gps_power_off_for_shutdown()` must exist for System OFF on boards with no GNSS driver. No GPIO is touched during
init: the GNSS driver needs the module powered and sending NMEA for its modem pipe to come up, so the lines are
configured on the first power-off request (`gpio_pin_configure_dt()` on every line each time, because a boot with the
GPS off never ran the power-on path).

**Off levels.** Reset and resetb asserted (the module is held in reset while its supply is gated, so it starts cleanly
at the next power-on), enable and rtcint de-asserted, VRTC de-asserted unless the standby keeps state. The sleep line
is the one difference between runtime and System OFF: runtime standby/off leaves it asserted, System OFF drops it, as
upstream, whose T1000-E `sleep_gps()` and `stop_gps()` drive GPS_SLEEP_INT high and only `powerOff()` drives it low.

**Power-on sequence** (from Arduino `target.cpp` `start_gps()`), in this order with 10 ms between steps: GPS_EN
asserted; GPS_VRTC_EN asserted (RTC power, critical); GPS_RESET asserted then released; GPS_SLEEP_INT asserted. The
levels are asserted/de-asserted, not physical: Arduino writes HIGH/LOW because its pins are all active-high. The path
is not T1000-E-only despite the macro name: `HAS_T1000_GPS_CONTROL` is `HAS_GPS_VRTC || HAS_GPS_RESET ||
HAS_GPS_SLEEP`, so a bare `gps-reset` alias routes a board here. heltec_wifi_lora32_v4, _v43 and thinknode_m9 arrive
this way, and all three declare `gps-enable` active-low.

**Software sleep** (boards with no GPS power control, e.g. RAK3401, whose 3V3_S rail is shared with the LoRa FEM):
both the MediaTek and the u-blox sleep command are sent, and the module that is not fitted ignores the other's bytes.
MediaTek (L76B) `$PMTK161,0` = standby, ~1 mA; u-blox ZOE-M8Q (RAK12500) UBX-RXM-PMREQ = backup. Any byte on
the UART wakes either, and NMEA resumes by itself. Neither command reaches a CASIC part (L76K/L76KB/Air530Z): those
ignore PMTK, UBX and PCAS12 sleep commands alike (verified on hardware, the maintainer's notes), which is
why their boards duty-cycle with a power GPIO. The RAK1910 is a u-blox MAX-7Q, not an L76K.

**The UBX-RXM-PMREQ wake source.** Frame `B5 62 | 02 41 | 10 00 | payload(16) | CK`; payload (protocol 23+):
version 0, duration 0 (infinite), flags 0x06 (backup + force), wakeupSources 0x28 = uartrx (bit 3) | extint0 (bit 5).
The frame used to send 0x20, extint0 only, with a comment calling it "UART RX (bit 5)". EXTINT is not routed to the
WisBlock connector on the RAK12500 (only UART/I2C, 1PPS, RESET, VDD, GND), so the module was told to sleep forever
with a wake source that could never be asserted: no NMEA at any baud and no I2C either (backup powers down DDC), and
a reboot did not help because the 3V3_S rail stays up. Confirmed on hardware: reseat, one fix, first standby, gone
again. 0x28 keeps the EXTINT path for a board that wires it. The module draws ~20 uA in this state (ZOE-M8Q at 3 V,
data sheet Table 13; the 15 uA hardware-backup figure needs VCC removed).

**GNSS UART suspend/resume (nRF UARTE only).** An armed UARTE RX holds HFCLK, ~0.5-1 mA on nRF52840, even with the
module off or silent, so standby/off suspends the UART device and every wake resumes it first. Verified symmetric in
`uart_nrfx_uarte.c` under the still-open modem pipe: suspend saves the RX-interrupt state, STOPRXes, disables the
peripheral and applies the sleep pinctrl; resume restores all of it. Other UART drivers (legacy `nordic,nrf-uart` on
the RAK4631, ESP32) are not gated in: their round trip is unverified and the HFCLK cost is UARTE-specific. Every GPS
UART node must carry a sleep pinctrl state (all do): without one, suspend fails after disabling RX while the PM state
stays ACTIVE, so the next resume no-ops with `-EALREADY` and the GPS is dead.
It is safe on boards without GPS power control since patch 0010. `uarte_pm_suspend()` used to busy-wait for RXTO with
no timeout after STOPRX. In interrupt-driven mode RX runs on a 1-byte buffer with no ENDRX_STARTRX short, so the
receiver stops after every byte until the ISR re-arms it, and suspend disables the ENDRX interrupt before STOPRX. Land
in that window with bytes still arriving and STOPRX hits an already-stopped receiver, no RXTO comes, and the caller
spun forever on the main thread (RAK3401 1W repeater on 1.16.6, CLI answering only "-> busy"). That is why the gate
once required power control: those boards cut the module first. Boards without it send the sleep commands, which a
module may ignore (CASIC parts; a MAX-7Q is protocol 14/15, older than the PMREQ we send) while it keeps streaming.
Patch 0010 bounds the wait (4 ms, then `nrf_uarte_disable()` force-stops the receiver) and clears the RX events, so
every nRF UARTE GPS board releases its UART in standby/off, including an optional GPS port with nothing fitted
(xiao_nrf54l15 uart21). The streaming-into-suspend bench case is in LLD 13.
The 5 ms settle before the suspend: every caller cuts module power just before, but a byte can still be in flight.
Waiting lets it finish and the RX ISR re-arm, leaving the receiver armed and idle when STOPRX fires, the state that
yields RXTO. 5 ms covers one character time at GNSS baud plus ISR latency; patch 0010 is the backstop.

### GPS manager (`adapters/gps/ZephyrGPSManager.cpp`, `gps_internal.h`)

**NMEA is ignored while disabled or in standby.** The GNSS driver fires callbacks as long as the UART has data, even
after GPS_EN is de-asserted (the module drains its buffer). On boards without power control the module stays powered
in standby and keeps streaming, so the callbacks are dropped for the whole standby.

**(0,0) fixes are rejected.** Zephyr's NMEA parser splits data across callbacks: `gnss_nmea0183_parse_gga` fills
altitude and fix status but not lat/lon, `gnss_nmea0183_parse_rmc` fills lat/lon, and a merged publish fires when GGA
and RMC share a UTC. If the chip emits GGA quality 1 while RMC is still 'V', `parse_rmc`'s early exit leaves lat/lon
at their previous value (zero at first boot, or stale) while altitude advances. Seen on the AT6558R (RAK WisMesh Tag)
in early acquisition; the Air530Z (ThinkNode M1) does not desync this way. (0,0) is never a real fix, and accepting it
would poison `current_pos`, telemetry and the node position, and count toward the good-fix gate.

**Satellite tally.** The GSV parser fills `gnss_satellite.system` from the talker ID, so the per-constellation count
(tracked satellites only) is the one direct proof that the boot-time PMTK353 / UBX-CFG-GNSS configuration was
accepted. A module still in its default yields GPS only.

**Acquire window.** Repeater: fixed 5-minute time-sync window after its first one (§29). First acquisition after enable: the long first-fix
window, spent once (`first_acquire_used`), after which the normal duty cycle applies whether or not a fix came.
A wake from a full power-off: the long window again, every time. Everything else: the warm timeout.
A fresh-fix request that arrives while already acquiring reschedules the timeout, so the requester gets a full window
from now: a telemetry request 25 s into a 30 s window would otherwise have 5 s, which in marginal signal means standby
before a usable fix. In always-on there is no timeout to extend.

**A wake does not reconfigure the module through modem_chat.** After GPIO power restore the chip needs ~300 ms to
boot, and `modem_chat_run_script()` blocks the caller on the system work queue, which may be busy with stale UART
data: a deadlock. CASIC settings are not persisted (no PCAS00, see the air530z driver), so they are re-sent blind a
second after power-on (`CONFIG_ZEPHCORE_GPS_REAPPLY`, the maintainer's notes).

**Boot with a GNSS device that is not ready.** The module transmits NMEA from power-up, before modem_chat opens its
DMA pipe; the UARTE collects overrun/framing errors, `modem_pipe_open()` fails and `device_init` returns an error.
The code waits for UARTE ERRORSRC to show errors (the module is transmitting), clears them, then calls `device_init`:
a hardware signal instead of a fixed delay. `uart_poll_in()` must not be used here: it corrupts the nRF52840 UARTE
DMA state and breaks modem_pipe's async receive.

**Feature detection lives in one block of `gps_internal.h`.** Every `HAS_GPS_*` predicate is a pure devicetree test
defined before first use. `HAS_GPS_UART` used to be defined ~500 lines below its first `#if`; an undefined identifier
in `#if` is silently 0, so the whole PMTK/UBX configuration path compiled to nothing on every board and GPS ran at
module defaults (GPS-only, no AOP). New predicates go into that block.

### Board (`adapters/board/ZephyrBoard.cpp`)

**ESP32-S3 `start dfu` / 1200-baud touch: reboot into the ROM download mode.** The USB CDC companion transport
(`boards/common/esp32s3_usb.conf`) hands D+/D- to USB OTG and disables USB-Serial-JTAG. USJ is what esptool drives to
enter download mode, so once our CDC device owns the port esptool's auto-reset is inert (DTR/RTS land on a Zephyr CDC
endpoint not wired to EN/BOOT) and only the BOOT button gets back to the bootloader. Three things are needed, in this
order:
1. `RTC_CNTL_FORCE_DOWNLOAD_BOOT` in `RTC_CNTL_OPTION1_REG`. It lives in the RTC domain, which a software reset does
   not clear, so the ROM comes up in download mode. Same register and sequence as Arduino-ESP32's
   `usb_persist_restart(RESTART_BOOTLOADER)`. The bit is set rather than the word written, although OPTION1 carries
   no other bits on this SoC.
2. `zephcore_usbd_detach()`, which must drop the D+ pull-up while OTG still owns the PHY, or the host sees no clean
   disconnect.
3. Clear `RTC_CNTL_SW_HW_USB_PHY_SEL` and `RTC_CNTL_SW_USB_PHY_SEL` in `RTC_CNTL_USB_CONF_REG`. Which USB controller
   the ROM appears on is a separate mux in the same RTC domain: Zephyr's DWC2 quirk layer claims the internal PHY for
   OTG at init (`usb_wrap_ll_phy_enable_external(hw, false)`), and the bits survive the reboot. Left alone the ROM
   comes up on USB OTG (303a:0009) instead of USJ (303a:1001). That is flashable (esptool reports "USB mode: USB-OTG")
   but only with `--before no-reset`, and esptool-js special-cases PID 0x1001 only, so browser flashers fail. Clearing
   SW_HW_USB_PHY_SEL returns the mux to hardware/eFuse control, whose default is USJ: what a power-on reset leaves.
   A no-op on builds that never took the PHY (repeater, observer, debug).
On builds whose console is USJ (repeater, observer, room server, debug) the pad is pulled low for 100 ms to give the
host its disconnect and then enabled again before the reset: the pad-enable bit survives a software reset and the ROM
never re-enables it, so leaving it off kept USJ off the bus until a power cycle. That was `start dfu` on every such S3
build. Scoped to the S3: C3/C6 use a different LP_AON register and never lose the port, classic ESP32 has no native
USB.

**`reboot()` leaves the USJ pad alone (2026-11-30, PR 120).** Since 2026-07-04 (`f8f62cd6`, for GH #43: a Heltec V4
repeater's port locking up on macOS after a web-flasher settings reboot) `reboot()` also dropped the USJ pad for
100 ms before `sys_reboot()`. That drop was itself a fault. On USJ-console builds (companions move the console to
uart0 and never compiled it) the port could stay enumerated but dead: no CLI, no ROM banner, and esptool failing with
"No serial data received" even with its USB reset. Only a replug recovered it, while the node kept running over the
radio. Reproduced 5/5 on a LilyGo T-Lora C6 and on a XIAO ESP32-C6 (by the PR author). On the bench XIAO ESP32-S3
repeater it hit whenever the host held the port open across the reboot: `dev` froze on the second held-open reboot in
both of two sequences, while port-closed reboots passed 6/6. With the drop removed the S3 passed 20/20 (10 held
open), the C6 boards passed every reboot, and `start dfu` still reached the ROM. That was the "XIAO S3 freezes on the
bench" symptom. ESP-IDF's `esp_restart()` and Arduino MeshCore's `ESP.restart()` do not touch the pad either; on
C3/C6 IDF keeps BBPLL on through the restart so USJ can log from the first-stage bootloader.
`rebootToBootloader()` keeps its drop and re-enable (above), because the host must see the app leave before the ROM
enumerates. Open: GH #43 itself (macOS with a browser flasher) was never retested, and its reporter never confirmed
that the drop had fixed it. If it returns, the fix must not take the port off the bus. The mechanism of the wedge is not
known, because the SDK OpenOCD has no ESP USB-JTAG driver to look inside the stuck chip. Bench files: a local tree
(test script `usj_reboot_test.py`).

**USB detach before every reset.** The OTG PHY on the ESP32-S3 survives a soft reset with D+ still pulled up, so the
stack is detached first (LLD 08 §17). The `#if` around the call must be exactly the condition CMakeLists uses to
compile `adapters/usb/ZephyrUSBCDC.cpp`, or the call site compiles against an implementation that is never linked
(findings #22: four undefined-reference bugs of that kind). Repeater/observer/room-server use the inner half alone;
the companion branch wraps it in `(LOG || COMPANION_USB || COMPANION_SERIAL)`, keyed off `ZEPHCORE_COMPANION`.

**Battery multiplier.** `Battery_mV = raw * VBAT_MV_MULTIPLIER / 4096`; the devicetree value
(`zephyr,user { vbat-mv-multiplier = <7200>; }`) wins over the Kconfig fallback.

## 18. Design notes (moved out of code comments, whole tree, 2026-10-06)

### GPS module configuration (`adapters/gps/gps_module_cfg.cpp`, `ZephyrGPSManager.h`)

**Configuration runs once, at boot.** `modem_chat_run_script()` blocks on a semaphore signalled from the system work
queue. Calling it after a GPIO power cycle can deadlock: the L76K needs about 300 ms to boot after power is restored,
modem_chat may meanwhile be processing stale UART data, and the script's completion callback competes with NMEA
processing. At boot it is safe, because the driver init has run and the chip is powered and sending NMEA. PCAS
settings are not persisted (nothing sends PCAS00), so what a power cut loses is re-sent blind after every power-on
(`gps_module_reapply_step`, `CONFIG_ZEPHCORE_GPS_REAPPLY`).

**The same deadlock is why GPS work is handed to the main thread (`gps_event_callback_t`).** GPS timer work items run
on the system work queue, and a blocking GNSS call from one of them would wait for a semaphore that the same queue
has to signal. The handlers only signal the callback, which posts an event; the main thread then runs
`gps_process_event()`.

**The module version string is the one proof of a working TX line.** `zephcore_gnss_version_get()` returns what the
GNSS driver captured from its version query (CASIC parts answer in-band as a `$GPTXT` sentence). It is weak so boards
whose driver has no version query still link; an absent symbol and an empty string mean the same to the report. On a
transport where every command is written blind, a captured reply is the only positive evidence that the MCU's TX line
reaches the module.

**All vendor protocols are sent to a slot that can hold any module.** The RAK WisBlock GPS slot takes several modules
(L76K, ZOE-M8Q and others), and `gnss-nmea-generic` is a passive NMEA listener with no configuration API. So the
PMTK, PCAS and UBX commands are all sent, and each module ignores the protocols it does not speak:
- PMTK is MediaTek's protocol, for genuine MTK parts (L76B and relatives). It does not apply to the Quectel
  L76K/L76KB or the Air530Z, which are CASIC silicon whose protocol specification contains no PMTK command.
- PCAS is for those CASIC parts (L76K/L76KB as RAK12501, Air530Z). Without it such a module in a generic slot would
  get no configuration at all. Boards that always carry one use the air530z driver and the GNSS API instead.
- UBX is for u-blox parts, which save their configuration (CFG-CFG), so those frames are effectively no-ops on later
  boots. CASIC parts do not persist theirs, hence the re-apply list below.

**Raw writes to the GPS UART are safe beside the driver's pipe.** `gps_uart_send()` uses blocking `uart_poll_out`,
one byte at a time through the TX register, and GNSS modules do not contend for that line. It is gated on
`HAS_GPS_UART` alone; the narrower power-control gate applies only to the software sleep commands, which are a
fallback for boards that cannot cut GPS power.

**u-blox NMEA output is trimmed (`$PUBX,40`) because of the link budget.** At 9600 baud about 960 bytes/s fit. With
multi-GNSS enabled a u-blox emits per second GGA, RMC, GLL and VTG, one GSA per constellation and a GSV burst that
grows with the satellite count: roughly 1030 bytes/s at about 26 satellites. The stream then does not fit in the
second it is generated in, sentences are truncated or dropped, and the symptom is not a slow GPS but one that seems
to have stopped: no parseable GGA, no fix. Enabling constellations without trimming is therefore harmful on a
9600-baud link. CASIC parts were already trimmed with `$PCAS03`. GLL, GSA and VTG are dropped outright (nothing in
the driver parses them) and GSV is kept only when the satellite tally needs it: about 1030 -> 650 bytes/s without
GLL/GSA/VTG, and about 160 without GSV as well.

**UBX-CFG-PRT is sent first.** It forces UART1 to 9600 8N1 with both UBX and NMEA enabled in and out. The module's
port configuration is persistent and not necessarily ours: RAK's own RAK12500 example, and any host using the
SparkFun u-blox library, calls `setUART1Output(COM_TYPE_UBX)` and `saveConfiguration()`, which stores "UBX only, NMEA
off" in the module's flash. Such a module stays silent on an NMEA-only host through power cycles and reflashes and
looks completely dead. Limitation: a module saved at another baud rate will not parse this frame either; recovering
needs a baud scan, which the devicetree's fixed `current-speed` does not allow.

**UBX-CFG-GNSS (u-blox M8).** GPS, Galileo, GLONASS and QZSS on; BeiDou and SBAS off.
- A config block is gnssId, resTrkCh, maxTrkCh, reserved0, flags[4]: eight bytes, and the payload must be exactly
  4 + 8*numConfigBlocks or the receiver rejects the message. An earlier frame omitted reserved0 (7-byte blocks, a
  39-byte payload where 44 was required), so no u-blox module ever accepted it.
- Only three major GNSS can run at once on M8, so BeiDou is disabled explicitly: if the module came up with BeiDou on,
  enabling three others would make four and the message would be refused.
- QZSS is enabled although it is regional and costs about 3 channels: u-blox require GPS and QZSS to be both on or
  both off (they share L1 C/A).
- SBAS stays off: it needs 30-60 s to download corrections, useless for fix-then-sleep.
- numTrkChHw = 0 and numTrkChUse = 0xFF (use the maximum available).
- resTrkCh must be 0 on the disabled blocks. The receiver validates the message atomically, and one bad block rejects
  all six: a revision that left SBAS at 1 and BeiDou at 8 was refused whole (RAK12500/ZOE-M8Q stayed GPS-only,
  sys=G8/R0/E0/B0).
- It is an M8 frame. u-blox 7 parts (the MAX-7Q on the RAK1910) have no Galileo or BeiDou and use another sigCfgMask;
  they refuse it and stay GPS-only. Sending an M7 frame blind as well is not safe: its sigCfgMask of 0 would disable
  signals on M8.

**UBX-CFG-NMEA selects NMEA 4.10.** The `$GAGSV` and `$GBGSV` talker IDs exist only from 4.10 and M8 firmware defaults
lower, so without it a fully successful CFG-GNSS would still show zero Galileo in `get gps diag`: a reporting limit
that looks like a configuration failure (Meshtastic has the same step). `gsvTalkerId` stays 0, the per-constellation
talker, which is what makes the tally work; 1 would put every GSV on the main talker.

**UBX-CFG-NAV5 sets a 5 degree elevation mask** (apply mask 0x0002, minEl only). Satellites near the horizon carry
more atmospheric noise and multipath. The dynamic model stays at the factory default (Portable), which suits fixed
repeaters, walking companions and vehicles. The frame once carried CK_B = 0x37 where 0xE7 was right, a one-byte typo
that made every receiver drop it silently, with no NAK.

**Order of the UBX frames.** NMEA 4.10 goes first, since it decides whether the constellations enabled next can be
reported. CFG-GNSS restarts the navigation engine, so it gets the long settle before what follows; at 50 ms the next
frames were being sent into a restarting receiver. CFG-CFG is last so it saves only what was accepted. That also
makes a rejected configuration sticky, which is why a frame bug here survives power cycles.

**Diagnostics (`gps_set_diag`, `get gps diag`).** Module configuration is sent blind at boot and runs once. With diag
on, the next GPS enable runs it again and records what happened, so an operator can power-cycle the GPS (`gps off`,
`gps on`) and read the outcome over the CLI on a release build. It is RAM-only. Only the raw-UART path can be re-run;
the API path goes through `modem_chat_run_script()` and is boot-only, so on API-driver boards the report keeps the
boot-time result.

**The re-apply list.** One sentence per step, written with `gps_uart_send()` and no settle sleep; the caller waits
each entry's gap with a work item, so the main thread spends only the UART time. Kept boot-only: UBX (already saved
to BBR and flash by CFG-CFG, and repeating it would rewrite the module's flash on every wake), PCAS02 (1 Hz is the
default) and PCAS06 (a query). Both constellation commands restart their chip's navigation engine, and a sentence
written into a restarting engine is lost, so each is followed by the restart settle: PMTK353 first, PCAS04 last. On a
MediaTek part that merely slept this costs one engine restart per wake, accepted by the architect on 2026-09-27: a
module that lost power would otherwise search GPS-only, which is slower. The PMTK sentences go only where the module
is unknown (the generic-NMEA path).

### Entropy and identity (`adapters/rng/ZephyrRNG.cpp`, `ZephyrRNG.h`)

**`mixIdentitySeed()` layers six stages** for the one-time first-boot identity key: (1) `sys_csrand_get` early;
(2) the HWINFO unique device ID (per-device uniqueness, public); (3) optional caller data; (4) hardware-timing
entropy; (5) `sys_csrand_get` late; (6) a second, independent timing window. The pool is conditioned through
AES-256-CTR, health-checked, and a degenerate result reboots. It blocks for about 450 ms. On ESP32 the primary source
is the HWRNG seeded by `bootloader_random` (stages 1 and 5) and the beat is a physical second source; on nRF the
CSPRNG and the beat are each strong.

**The two-clock beat.** One physical source for every board: count CPU cycles across a fixed interval of an
independent low-frequency oscillator. The clocks come from different sources, so the count fluctuates with the slow
oscillator's phase noise. The fast counter is `timing_counter_get()` (DWT on Cortex-M, CCOUNT on Xtensa; needs
`CONFIG_TIMING_FUNCTIONS` and one `timing_init()`/`timing_start()`). The slow clock is chosen by rule:
- ESP32: the RTC-slow oscillator through `esp_rtc_get_time_us()` (internal ~136 kHz RC, independent of the
  XTAL -> PLL CPU path);
- a board whose Zephyr system timer runs below 1 MHz: that timer is a low-frequency oscillator in another domain
  (nRF's 32.768 kHz RTC off LFXO/LFRC), so `k_cycle_get_32()` serves. This requires the LF clock not to be synthesised
  from HFCLK, true for every BLE-capable nRF configuration, and the health check catches a violation;
- otherwise (system timer at CPU frequency: STM32WL SysTick, nRF54L 1 MHz GRTC): no independent slow clock, and the
  timing stages are skipped. Such boards rely on their TRNG through the CSPRNG stages.
The window is 500 us, from an ESP32 sweep: 120/250/500/1000 us gave 1.85/3.04/3.81/5.14 bits per sample, and 500 us is
the knee. The full 32-bit delta is mixed.

**The CPU-jitter fallback was removed.** Sampling `k_cycle_get_32()` deltas (Stephan Mueller style) carried entropy
only where the cycle counter was already in another domain than the CPU, and every such board is one the beat covers.
Where the counter shares the CPU's clock the loop is deterministic: measured dead on ESP32, thousands of identical
deltas, about 0 bits.

**The health check proves that the beat varies, not that it is random.** It is an online check in the style of NIST
SP 800-90B, a repetition count plus a distinct-value check over the window with scalar state, and it detects a stuck
source such as a frozen slow clock. In the report line `distinct` is capped at 8 by the sampler, so 8/8 means "at
least 8" and the pass threshold is 5; `maxrep` is the longest run of identical deltas and 32 fails. Per-sample entropy
is characterised offline by the selftest's window sweep (an in-path estimate would need a 16k-slot histogram).
There are deliberately no statistics on the conditioned output: AES-256-CTR makes any input look uniform, so they
would read perfect for a near-zero-entropy seed. `setSeedHealthQuiet()` is for `tools/rng_selftest`, which
calls the mixer thousands of times; on a node the report is printed once, at identity generation, and is the only
record of what the sources did for a key that is then permanent. Exception (2026-12-21, GH #138): a companion whose
`zephyr,console` is its companion port (`main_companion.cpp` `COMPANION_PORT_IS_CONSOLE`, the same choice as
`ZephyrCompanionUSB.cpp`: RAK4631 and the other nRF52840 CDC consoles, Heltec V3 `uart0`) stays quiet. The report's
`->` contains the frame start `>`, so an app that opened the port at power-on read `-> FAIL` as a header for 0x4620
bytes and never got `SELF_INFO` (reproduced by xejarque in MeshBench/Renode, RAK4631, 3/3). Boards whose console is a
separate device keep the report; servers keep it (text CLI). Upstream MeshCore prints no seed report.

**Extraction through AES-256-CTR.** On the advice of the author of upstream MeshCore PR #2280, the conditioning step
is a stream cipher and not a truncated hash; for a 32-byte Ed25519 seed that is design hygiene more than security, at
similar cost. Construction, in the style of the NIST SP 800-108 counter-mode KDF: extract with SHA-256(pool) as the
AES-256 key, expand with AES-256-ECB over counters 0, 1, 2..., and concatenate the ciphertext blocks (no plaintext
XOR, since the plaintext would be zero). It uses the PSA crypto API. Every failure path reports the failing step and
the raw `psa_status_t`: a failure here is a panic-reboot loop that the user sees as a dead board (GH #88 on the
ttgo_tbeam), and the status is the only thing that says which step failed.

**ESP32: `bootloader_random_enable()` during collection.** WDEV_RANDOM receives hardware entropy only while Wi-Fi or
BT is enabled (Zephyr's `entropy_esp32.c`), and `sys_csrand_get()` maps straight to it. Every caller of the mixer runs
before RF is up, and repeater and room-server builds never enable RF, so stages 1 and 5 contributed nothing on ESP32
and CPU jitter was the only source; it was seen failing its health check on a ThinkNode M9 while deriving a permanent
key. `bootloader_random_enable()` puts the SAR ADC into continuous sampling and mixes its noise into the HWRNG, which
Espressif's header sanctions from application code while RF is down. It is disabled again at the end of collection,
before extraction. It is unsafe once RF or the ADC is in use: the mixer must not be called after `bt_enable()` or
beside a battery read on ESP32.

**Stage 4 is skipped on POSIX.** On native_sim the simulated clock advances only when Zephyr threads yield, so
`k_uptime_get()` is frozen while the sampling loop spins and the loop would never end. Linux has `/dev/urandom`
behind `sys_csrand_get`.

**`generateFirstBootIdentity()`** mixes a seed, derives the Ed25519 keypair and retries, up to 100 times, when the
public key starts with the reserved 0x00 or 0xFF; exhausting the cap panics and reboots (100 reserved prefixes in a
row has a probability near 10^-211 with a working CSPRNG). The intermediate seed is wiped. Roles call it from the
`loadIdentity` fall-through and do not open-code the sequence.

### Board, sensors, LEDs, battery

**Power-off releases the board's power latch last (`adapters/board/zephyr_poweroff.c`).** Only soft-power boards have
one (`zephcore,poweroff-gpios`). The pins are ordered loads first, latch last, and the step before must have seen the
button released: on these boards the button is also the power-on input, so dropping the latch while it is held would
let the I/O controller latch the rail again at once. On battery the call does not return, since the supply is gone;
on USB the rail may be held up externally and the code falls through to System OFF.

**Sensors behind a switched rail are initialised on first use (`adapters/sensors/ZephyrEnvSensors.cpp`).** Such a
part cannot be probed at POST_KERNEL: regulators come up at priority 75 and sensors at 90, typically microseconds
later, and a `regulator-boot-on` rail never applies its `startup-delay-us` (`regulator_common_init` takes the
refcount-only branch, so `regulator_delay()` never runs). The node is marked `zephyr,deferred-init` and initialised
from `sensor_ready()`, when the rail has had the whole boot to settle (the i2c0 comment in the MeshTracker X1 DTS
describes the failure). The call is safe for every candidate. A device that came up
at POST_KERNEL answers `-EALREADY`, so the function reduces to `device_is_ready()`. **Since the 2026-10-22 Zephyr
pin** (`339674057df`) a device whose init failed stays uninitialised, so for an absent, non-deferred part (most
boards declare several alternative nodes) `device_init()` runs the driver's init once more at probe: one extra
failed I2C transaction per absent node at boot and a second driver error line in debug logs. Those drivers fail at
the chip-ID read before acquiring anything, so the retry is harmless; the probe runs once per boot. Before that pin
a failed init was marked initialised and `device_init()` answered `-EALREADY` for it too.

**T1000-E analog sensors (`adapters/sensors/t1000e_analog.c`).** The NTC table holds the resistance in ohms for each
degree from -30 C (index 0) to +105 C (index 135), a 10k-at-25C part with an effective beta of about 3250. Seeed's
firmware carries a parallel array of temperatures, which is the index minus 30, so only the resistances are stored.
Seeed's source also defines a beta of 4250 beside the table; it is dead code there and does not describe this curve,
so the table must not be replaced by a beta formula using it. For the photocell, Seeed maps the divider voltage onto
0-100 with a dead band at each end. `LIGHT_SPAN_MV` equals `LIGHT_MAX_MV - LIGHT_MIN_MV` today but is its own constant
on purpose: the stock firmware treats the divisor as an independent number (subtract the 80 mV floor, divide by 2400,
clamp at the top), and deriving it would let a change to either endpoint move the scale away from the stock readings.

**LED modes (`helpers/led_gate.h`).** The mode values of the two per-LED settings live in `led_gate.h`, not in
`NodePrefs.h`, because the consumers of the heartbeat modes are C (`helpers/ui/ui_common.c`) and `NodePrefs.h` is
C++; `NodePrefs.h` includes the header, so there is one definition. `leds.radio` selects what the LoRa activity LED
(the `lora-tx-led` alias) reacts to. TX is value 0 on purpose: it is what every node did before the setting existed,
so an absent byte in an old prefs file, a short read and a zero-filled byte all decode to it; the same holds for
`LEDS_HB_ALL`. The modes sit below the master gate (`set leds off` wins) and are read through lock-free snapshots,
because the consumers run on other threads than the CLI that writes them: the heartbeat on the system work queue, the
activity LED on the radio's TX path.

**Message flash follows `leds.hb` (2026-10-22).** `ui_led_flash_msg()` (the immediate pulse the button UI fires on a
received DM or channel message while no app is connected) used to check only the master gate, so `set leds on;
set leds.hb off` still blinked on every message. It now fires only in `LEDS_HB_ALL` and `LEDS_HB_UNREAD`, the two
modes that show message activity. `ui_led_flash_shutdown()` stays under the master gate only and ignores `leds.hb`,
so `leds on` + `leds.hb off` is the way to keep a display-less node (T1000-E) dark in use while it still blinks at
power-off with the buzzer muted. Reported on the T1000-E against `4e880df`, which made `set leds off` suppress the
shutdown flash; that part is intended and unchanged.

**Shared LED pin.** On 8 of the supported boards the `lora-tx-led` alias is `led0`, so the heartbeat cycle and the
radio activity LED drive one GPIO from two modules. Without arbitration they clip each other: the heartbeat's
off-work clears the pin in the middle of a transmit, and `onAfterTransmit()` truncates a heartbeat pulse.
`ZephyrBoard` raises a hold for the transmit window and for each RX pulse, and the heartbeat handlers skip lighting
and clearing the pin while it is held. Boards whose pins differ compile the check out (`ZEPHCORE_LED_PIN_SHARED`).

**PWM LED and brightness (2026-10-09).** A board that aliases `heartbeat-pwm-led` and/or `lora-tx-pwm-led` to a
`pwm-leds` node drives that LED through `zephcore_led_pwm_write()` (`led_gate.c`) at `leds.brightness` percent; the
PWM alias wins over `led0` / `lora-tx-led` in both `ui_common.c` and `ZephyrBoard.cpp`. Three boards do today
(`heltec_t096`, `heltec_wireless_tracker_v2`, `heltec_wifi_lora32_v43`), all with both aliases on one node, so the
shared-pin arbitration above applies to them too. A fourth, `sensecap_solar` (2026-11-08, upstream `f9c54a14`),
aliases only `heartbeat-pwm-led` (white, P0.15, PWM0 at 1 kHz); its TX LED stays the blue GPIO `lora-tx-led`, so the
pins differ and the arbitration compiles out. The capability is one hidden Kconfig symbol,
`CONFIG_ZEPHCORE_LED_PWM`, which follows the two aliases (`dt_alias_enabled`) and `select`s `PWM`; no board sets
`CONFIG_PWM` by hand for its LED. The same symbol keeps `server_main_common.cpp` and `main_observer.cpp` from
configuring `led0` as a GPIO at boot. On these boards `led0` is the same pin as the PWM LED, and on ESP32
`gpio_pin_configure()` re-routes the pin to the GPIO output signal (`esp_rom_gpio_matrix_out(pin, SIG_GPIO_OUT_IDX)`
in `gpio_esp32.c`) while the LEDC driver routes its signal only once, in init: the LED then stays dark with no
error (seen on a V4.3 repeater, PR #79). nRF52 is not affected, but the skip is gated on the capability, not the
SoC. Open: `CLI_HAS_HB_LED` and the skip both assume a PWM LED board also has `led0` on that pin; a board with a
PWM heartbeat LED and no `led0`, or with a separate GPIO `led0`, needs them revisited.

**Per-board default brightness (2026-11-08).** `CONFIG_ZEPHCORE_LED_DEFAULT_BRIGHTNESS` (0-100, default 100, only
with `CONFIG_ZEPHCORE_LED_PWM`) feeds `ZEPHCORE_LED_DEFAULT_BRIGHTNESS_PCT` (`led_gate.h`), hence `initNodePrefs()`
and a new node's `leds.brightness`. `sensecap_solar` sets 10, as upstream's SenseCAP Solar repeater (10% duty, there
in the repeater env only; ours in every role, since the white LED is the heartbeat in every role). A node that
already has a `prefs.json` keeps its saved value (`ConfigSerializer` writes every field, so 100 is on disk). Between
pulses the duty is 0%, at which Zephyr's `pwm_nrfx` stops the peripheral and drives the pin low: the stop upstream's
`SenseCapSolarBoard::loop()` does by hand to keep HFCLK off. Upstream's timing (100 ms every 5 s) and its steady LED
during BLE OTA are not taken: our heartbeat timing is shared by all boards (20 ms every 4 s), and `start ota` resets
into the bootloader. Not HW-tested (no SenseCAP Solar on the bench); visibility of a 20 ms pulse at 10% unchecked.

**Generic battery curve (`helpers/battery_curve.c`).** A single-cell LiPo OCV curve of 21 points at 5 % steps, from
measured discharge data: an 11-point base expanded by linear interpolation for better resolution at the knee. Index 0
is 100 % at 4190 mV, not 4200 mV, which is the charge ceiling seen across several boards after the charger goes to
maintenance mode; index 20 is 0 % at 3100 mV.

## 19. 1.17.7 additions (pre-release document check, 2026-10-07)

**Battery voltage from an nPM1300 charger** (`3b886b8`, 2026-10-02, `adapters/board/ZephyrBoard.cpp`). The XIAO
nRF54LM20A has no divider on an ADC pin: the PMIC measures VBAT with its own ADC, and Zephyr exposes that through the
sensor API (`nordic,npm1300-charger`, `SENSOR_CHAN_GAUGE_VOLTAGE`), not the fuel-gauge API. `readBattMilliVolts()`
takes that path when the board has no fuel gauge and the charger node is enabled (`HAS_PMIC_CHARGER`); a failed read
returns 0. It gives voltage only, so the percentage comes from the discharge curve, as on ADC boards.

**`sensor list` rejects a negative start index** (PR #100, 2026-10-05, `helpers/CommonCLI.cpp`). `_atoi()` returns a
`uint32_t` that is stored in an `int`, so a start of 4294967295 became -1 and passed the `start >= end` guard; the
loop then asked the sensor manager for a negative index, got NULL and passed it to `%s`. The guard is now
`start < 0 || start >= end`. `sensor list` is an admin command, so this was reachable over the air. Left as it is:
the page loop bounds `snprintf` with `CLI_REPLY_SIZE`, more than a remote reply holds; `ZephyrSensorManager` has one
short setting (`gps`), so nothing reaches that limit.

**MCU temperature on ESP32-S3/C3/C6** (GH #107, 2026-10-09, `adapters/board/ZephyrBoard.cpp`,
`boards/common/esp32_coretemp.overlay`). `getMCUTemperature()` looked the sensor up by the nodelabel `temp`, which
only the Nordic SoC files have, so every Espressif board returned NaN: no MCU temperature in telemetry, and
`LoRaRadio::imageCalMaintenance()` never ran on the ESP32 boards with an LR1110 or LR2021 (ThinkNode M9, Meshnology W12),
because it returns early without a board temperature. The lookup is now the `die-temp0` alias where the SoC dtsi
declares one, else the nodelabel `temp`. Every Espressif SoC dtsi with the part has the alias, pointing at a
disabled `coretemp` node; the node is enabled by an auto-included overlay (LLD 01 §13). No Nordic, STM32WL or MG24
board we build defines the alias, so those take the same path as before. This also settles the
`getMCUTemperature` part of D15 (the comment said nRF52840 only).

Still NaN: the classic ESP32 (TTGO LoRa32, T-Beam: no node, no Zephyr driver), the LoRa-E5 mini and the XIAO MG24
(node not enabled). Upstream reads the classic part with `temperatureRead()`; not ported.

Sleep, from the HAL source, not measured: on S3 and C3 `esp_light_sleep_start()` powers the SAR/tsens block down
and up around each sleep (`sar_periph_ctrl_power_disable/enable`), and the install path does not touch the sleep
power domains. On C6 the install keeps `ESP_PD_DOMAIN_RTC_PERIPH` on in sleep, which Zephyr's
`soc/espressif/common/power.c` already does. The reporter measured a V4.3 repeater about 20 C cooler than stock with the sensor
enabled, so light sleep was still entered there.

## 20. Fix validation: satellite solutions only, five in a row (2026-10-12)

**Rule.** A validated fix is `GPS_GOOD_FIX_COUNT` (5, was 3) consecutive good fixes. A good fix is a satellite
solution, `GNSS_FIX_STATUS_GNSS_FIX` or `GNSS_FIX_STATUS_DGNSS_FIX`, with at least `GPS_MIN_SATELLITES` (4).
`GNSS_FIX_STATUS_ESTIMATED_FIX` (GGA quality 6, dead reckoning) is handled as no fix: it does not count, it resets
the count, and it does not update `current_pos`. One function decides, `gps_fix_is_real()`.

**Why.** The old test was `fix_status >= GNSS_FIX_STATUS_GNSS_FIX`, and the enum puts ESTIMATED (3) above GNSS (1)
and DGNSS (2), so estimated epochs counted. An estimated epoch is the module's last position and its own clock; no
satellite has confirmed either. The fix callback writes the clock unconditionally (GPS is the one path allowed to
move it backwards) and arms the 7-day mesh time-sync suppression, so a wrong time accepted here is written, kept
across reboots, and cannot be repaired by the mesh.

**Field report (1.17.7, SenseCAP Solar P1 repeater, `gps duty 172800`, `gps standby 172800`).** A wake at about
13:52 UTC wrote about 10:57, 2 h 56 min back; the fix before it (about 10:50) and the one after it (about 15:03)
wrote the right time. `get meshtimesync` showed 14 of 16 voters 10542 s ahead and `hold (suppressed) sup=167h`, no
step applied since boot, uptime continuous. The wakes were off the 48 h duty: a telemetry request from any client
above guest wakes a server's GPS (`gps_request_fresh_fix()`), confirmed over the air from a companion holding a
read-only ACL entry.

**Bench (same day, a P1 under open sky, generic NMEA driver with the sentence dump).** After a wake from the
supply-kept standby the L76KB sends RMC `V` with its own clock, then GGA quality 6 with RMC `A` mode `E` for one
to five seconds, then quality 1. One wake had five estimated epochs in a row with 6 to 7 satellites, which the old
gate accepted at the third. The module's clock through standby is not dependable: after 3 minutes it was right to
the second on some wakes and gone (empty time fields, a 30 s search) on others, after 8 and 15 minutes gone. A wrong
time was never seen on the bench, so that the reporter's old time arrived in estimated epochs is an inference; the
rule closes that path whatever the module's reason. With the rule, four wakes wrote the clock within 1 s, each
after five quality-1 epochs.

**Cost.** Two more seconds awake per fix, and the seconds the module spends in estimated mode.

**Not done.** A check of a new GPS time against the previous GPS time plus elapsed uptime (it would also catch a
module that reports a satellite fix with a wrong time; none was seen). The parser publishing an old UTC when RMC is
`V` and GGA is valid (§17, "(0,0) fixes are rejected") is still only guarded for (0,0); it was not seen in about
900 epochs on the L76KB. Whether a telemetry request should wake a server's GPS at all.

**Tooling notes.** The air530z wrappers have no sentence dump: raw GGA/RMC on a board that uses that driver needs
an overlay replacing the node with `gnss-nmea-generic`. `gps_debug.conf` leaves the logging thread at 768 B and
the image reset on every GPS fix (boot reason "crash 2 in logging") until
`CONFIG_LOG_PROCESS_THREAD_STACK_SIZE=4096` was added; `debug.conf` sets 2048. Not changed in the repo.

## 21. Boot probe: no module fitted (2026-10-15, GH #107)

**Problem.** Boards with an optional GPS header carry an unconditional GNSS node (Heltec V3/V4/V4.3, RAK4631, XIAO
nRF54L15 and others), so `gps_available` is true whether a module is fitted or not. A server defaults to GPS on, so
with nothing fitted it held the module power, the GNSS UART and the SoC light-sleep lock for the whole 5-minute
time-sync window at boot, every 48 h, and again for 5 minutes after every telemetry request above guest
(`gps_request_fresh_fix()`). Reported on a Heltec V4.3 uplink repeater: no light sleep for minutes after each
telemetry request; disabling the GPS UART in the overlay fixed it. On a companion the cost is the first-fix window
at boot and the warm window every duty wake.

**Rule.** The first acquire window since boot (boot, or the first `gps on` when the GPS was off at boot) records
the driver's parsed-sentence count (`zephcore_gnss_rx_count()`, patch 0005, GGA and RMC) and checks it
`GPS_PROBE_MS` later. Unchanged: `gps_probe_check()` powers the module off (full power-off), releases the UART and
the sleep lock, sets the state to OFF and `gps_available` false until the next boot. `prefs.gps_enabled` is not
touched, so a module fitted later is found at the next boot. The mains re-send `ui_set_gps_available()` after every
GPS event, so the button UI drops its GPS item. A window that ends earlier (five good fixes) cancels the probe; a
`gps off` during the probe re-arms it for the next enable. Always-on (interval 0) gets the probe too.

**Upstream.** `EnvironmentSensorManager::initBasicGPS()` waits up to 5 s for any byte on `Serial1` at boot and
otherwise sets `gps_detected = false`, which hides the GPS setting. Same outcome here: `isGPSDetected()` is
`gps_is_available()`, so `gps` answers `Error, gps provider not found` (`Can't find GPS` before §23), `gps on`
answers `Error, gps toggle not found`, and `get gps` answers `> not found`.

**Why the sentence count, not the position callback.** The NMEA matcher publishes only once GGA and RMC agree on
a valid UTC, so a healthy module searching the sky (no time yet) produces no callback at all; the count rises with
every parsed sentence, fix or not. The old "repeater acquire window had no GNSS callbacks" warning rested on the
callback and could fire with a module streaming; it is removed with `gnss_activity_seen_this_cycle`. Both drivers
the boards use (`gnss-nmea-generic`, `luatos,air530z`) export the count; a driver without it gets no probe.

**Why 10 s.** NMEA comes at 1 Hz from power-on; upstream allows 5 s for the first byte (its issue 2258: cold-start
modules can take several seconds). The probe needs a whole parsed GGA or RMC, not one byte, so twice that. The
probe runs on the boot path only, so the margin costs 10 s of awake time once per boot on a board without a module.

**Known limits.** A module at the wrong baud, or with GGA and RMC turned off, is reported as not fitted; it could
not give a fix either. A module that starts talking more than 10 s after power-on is missed until the next boot;
none is known on a supported board.

**Verification (2026-10-15).** `role_builds.sh gps107` 10/10 against `ut1015` the same day: flash +16 to +376 B,
RAM +0 to +64 B (ESP32 DRAM +48 to +56 B), no new compiler or Kconfig warnings. Host tests 123/123. Not run on
hardware: no bench board was connected. To do: a module-less board (XIAO nRF54L15 repeater: optional node on
`uart21`) shows "no module detected" 10 s after boot and `gps` answers `Can't find GPS`; a fitted one (T1000-E,
Wio) shows "Module detected" and fixes as before; a companion booted with GPS off is probed at its first `gps on`.

### XIAO nRF54L15 LF clock (2026-11-01)

Upstream `dd7326dbc06` (2026-10-19) ported the deprecated `K32SRC_RC` Kconfig of the board's cpuflpr defconfig to devicetree by adding `k32src = "rc"; k32src-accuracy-ppm = <250>;` to the `&lfclk` node shared by both cores. The cpuapp never asked for RC, so the application core silently moved from LFXO to LFLPRC (RC calibration every 4 s, 250 ppm advertised to the BT controller). The board has a 32.768 kHz crystal and upstream still enables `&lfxo`, so `boards/nrf54l/xiao_nrf54l15/board.overlay` sets `k32src = "xtal"; k32src-accuracy-ppm = <20>;`. Both variants were flashed to hardware: each boots, advertises and passes five reset-reconnect cycles over BLE; the crystal is kept for accuracy and to avoid the calibration wakeups. The ME25LS02 (no crystal) stays on RC.

## 22. T-Impulse Plus charger: SGM41562 (2026-11-11)

**Problem.** Field report (Discord, 1.18.1/1.18.2, and vanilla MeshCore 1.18.0 alike): the battery stayed at
3.90 V / 72% after a night on USB, BLE dropped repeatedly, and the unit only charged after LilyGo's test firmware
had been flashed once, until the battery was fully discharged. LilyGo support confirmed the charger must be
programmed by firmware. ZephCore left the charger's I2C bus disabled.

**What the datasheet says** (SGM41562, April 2021, in LilyGo's T-Impulse-Plus repo, `information/`). 7-bit
address 0x03, ID REG0B = 0x04. Power-on reset, REG_RST and watchdog expiry all put the chip in "default mode":
REG01 CEB = 1, so the battery does not charge. REG05 resets to 0x7A: WATCHDOG = 11 (160 s), EN_WD_DISCHG = 0, so the
watchdog runs only while input power is present. On expiry it switches Qbypass and Qswitch off for tRST_DUR
(4 s default), which power-cycles SYS and so the MCU, then resets the registers. Unprogrammed on USB, the board
reboots every ~164 s and never charges — the reported BLE drops and the "spontaneous reboots" in the board README.
Even with WATCHDOG programmed to 00, the chip forces it to 01 (40 s) when valid input is detected and on each nINT
pulse, until the next I2C write of any register restores the programmed value. LilyGo's state survived a
reflash because only POR, REG_RST or watchdog expiry clear it.

**Implementation.** `boards/nrf52840/lilygo_timpulse_plus/board_init.c` (via the board-file hook, LLD 01 §17),
I2C1 on P1.08 (SDA) / P0.11 (SCL) at 100 kHz, `SYS_INIT` POST_KERNEL 60. If REG0B reads 0x04 it writes LilyGo's
`cpp_bus_driver` `Sgm41562xx` `kInitSequenceAb` values (the sequence that driver uses for ID 0x04), REG05 first:

| Reg | Value | Effect |
|---|---|---|
| 05 | 0x1A | watchdog off, termination on, safety timer on, 5 h |
| 07 | 0xB7 | PCB OTP off, input-voltage loop on, TJ_REG 120 °C, VSYS 4.55 V |
| 06 | 0x40 | NTC off (no thermistor on this board per LilyGo), FET_DIS 0, all INTs unmasked |
| 08 | 0x40 | IIN_LIM_REL: input current limit released |
| 01 | 0xA4 | CEB 0 (charge on); tRST_DGL 16 s, tRST_DUR 4 s, HIZ off, VBAT_UVLO 2.76 V as default |

Charge current (128 mA), CV voltage (4.2 V) and termination (3 mA) stay at defaults, as LilyGo leaves them.
LilyGo's driver first sets REG_RST and waits 120 ms; ZephCore skips that so boot is not delayed and charging is not
interrupted on every reset. All registers that matter are written explicitly, and nothing but LilyGo's firmware has
written the others. A delayed work item runs every 20 s on the system workqueue: it reads REG01. If CEB is set
(the chip reset), it applies the whole table again. Otherwise it rewrites REG05, which cancels a re-armed 40 s watchdog.
nINT (P0.16) is left unconfigured; it must never be driven low, because holding it low for tRST_DGL disconnects
the battery.

**Not done.** Charger status (REG08 CHG_STAT, PG_STAT) is logged once at boot but not fed into the battery
display or telemetry. The IMU on the same bus is still unused.

**Verification (2026-11-11).** `west build -b lilygo_timpulse_plus zephcore --pristine` clean (FLASH 58.85%,
RAM 83.09%; the only warning, SETTINGS_FILE_PATH, is also on the base). Not run on hardware. To do: from a flat
battery, flash and leave on USB. The log shows "SGM41562 charging enabled" and no 'back at defaults'
lines. The voltage climbs past 4.0 V, and the unit does not reboot every ~3 minutes on USB.

## 23. Upstream's GPS CLI (2026-11-12, upstream #3753 and after)

Upstream reworked its GPS commands into `CommonGpsPrefs` (`6c9600e1`, `d49621c8`, `c06def2f`, `36b53d8d`, `4ac1ed1d`).
The command set and replies are taken; the GPS stays ours (`ZephyrGPSManager`), so each command maps onto it.

**Code.** `helpers/gps_cli_text.{h,cpp}`: parsing of `gps period` and the reply text (`gps`, `gps fix`,
`gps fix_stats`, durations), no Zephyr dependency, host-tested (`tests/unit/gps_cli_text_tests.cpp`,
UNIT-GPSCLI-001 to 006). `CommonCLI::handleGpsCmd()` fills a `gps_cli_view` from the manager and runs the commands
in upstream's order (`gps once` before `gps on`, matched by prefix as upstream). `gps setloc` and `gps advert` stay in
`CommonCLI::handleCommand()`, as upstream; all of them now reply `OK` / `Error, ...` as upstream.

**Mapping.**
- `gps period` is the duty interval (`prefs.gps_interval`, `set gps duty`). Upstream's period means the same thing:
  stop after a fix, start again after the period; 0 = continuous. Setting it also turns the GPS on and saves both, as
  upstream. Values are clamped as `set gps duty` (10 s to 1 week): upstream has no bounds, ours keep the standby timer
  and the acquire window meaningful. prefs.json keeps `gps.int`; upstream's new `gps.period` key is not written. The
  file format is an invariant (AGENTS), and no prefs.json is exchanged with upstream.
- `gps` status: activity `active` = ACQUIRING, `waiting` = STANDBY, `inactive` otherwise; upstream's `off(hw)` (a
  hardware GPS switch read back) has no source here. The sats and age come from the last real fix
  (`current_pos`), not only the last validated one, as upstream's cached last fix.
- `gps fix`: live = acquiring and a fix within 2 s (1 Hz NMEA), where upstream asks the parser's current validity.
- `gps once`: `gps_start_once()`. From off, one bounded window (the cold-start one), then `gps_power_down()` instead
  of standby; `gps_enabled` is true meanwhile so telemetry and the status line read "on", nothing is saved and the
  enable callback is not called. `gps on` during the window keeps the GPS on and reports it as a normal enable;
  `gps off` ends it. In standby or acquiring it is `gps_request_fresh_fix()`. `-s` changes nothing: every validated
  fix sets the clock here (upstream needs it because its clock sync is a separate request).
- `gps fix_stats`: TTFF from `gps_start_acquiring()` to the window's first good fix (a satellite solution with 4+
  satellites, the same test the five-fix validation counts, §20), recorded in the GNSS callback under `gps_mutex`; a
  miss when a window ends (standby or the end of a once window) without one. Upstream counts the parser's first valid
  fix. `gps off` mid-window counts neither, as upstream's `stop()`.
- `gps sync` keeps `Error, gps is off` where upstream records a pending sync for the next fix.

`gps_enable()` was split into `gps_power_up()` / `gps_power_down()` so the once window can end in off without the
enable callback; `gps_windowed()` (duty cycling or a once window) replaced `gps_duty_cycling()` where a window must
end (timeout armed, FIX_DONE posted, fresh-fix extension, live interval change).

**Companion over the air.** Upstream's companion now runs `CommonGpsPrefs::handleCommand()` in `MyMesh::handleCommand()`,
so `isUpstreamCompanionCommand()` lets `gps`, `gps fix`, `gps once`, `gps on`, `gps off`, `gps period`, `gps sync`,
`gps fix_stats`, `gps diag` through, and `get/set adc.multiplier` (upstream `da1828fd`). `gps setloc` / `gps advert`
stay local: upstream's companion has neither.

**Not taken.** Upstream's `gps.period` prefs key and the ui-new GPS-screen action (`6eea5e71`). The GPS guard
followed in §24.

## 24. GPS guard (2026-11-12, upstream #3753 #3801 #3813 #3817)

Upstream's opt-in `GPS_GUARD` (`src/helpers/sensors/GpsGuard.h`, `d644f0a5` and follow-ups `181041ac` `eea64ffb`
`fbd20ac6` `d72f67d3` `8c7e1a8f` `196ca977` `79e0f4ea` `b920e7d2`): a spoofed GPS can move a fixed node anywhere
and push its clock into the future, which breaks timestamps and replay protection until set by hand.
`CONFIG_ZEPHCORE_GPS_GUARD` (default n, as upstream's build flag), `_FENCE_M` (1000) and an optional region box
(`_REGION`, `_LAT/LON_MIN/MAX_E6`, upstream's `GPS_GUARD_LAT_MIN` ... defines).

**Code.** `helpers/gps_guard.{h,cpp}` is upstream's class with `millis()`, `__DATE__` and the region defines
passed in (`now_ms`, `FIRMWARE_BUILD_EPOCH`, `setRegion()`), so it runs on the host (UNIT-GPSGUARD-001..006).
Same constants and status text. One change of shape: `checkFix()` returns REJECT / SETTLE / TRUSTED where
upstream returns a bool, because our five-fix validation (§20) counts the settling fixes too.

**Where it sits in `ZephyrGPSManager`.**
- `gnss_data_cb` (system workqueue, under `gps_mutex`): every real, non-(0,0) fix goes through `checkFix()` with
  HDOP from GGA (`gnss_info.hdop` / 100, tenths) and the fix's UTC. REJECT resets `consecutive_good_fixes` and
  returns; SETTLE counts towards validation but does not update `current_pos`; TRUSTED updates `current_pos`.
  Validation needs five good fixes and a trusted last one, so with matching counts the guard adds no time, and
  `current_pos` (telemetry, `gps`, `gps setloc`) only ever holds a trusted fix, as upstream reports no unverified
  position. A non-fix calls `noFix()`.
- `gps_process_event()` (main thread): before `gps_fix_cb`, `acceptTime(utc, rtc_now)`; the RTC comes from
  `gps_set_clock_source()`, registered by both mains. A refused time is passed as 0, so the callback sets the
  position but not the clock, and `gps_time_synced` is cleared so the phone or MeshTimeSync may set the clock.
  `gps_time_synced` is now set here, when a time is taken, instead of at validation in the callback; without the
  guard that differs only when the UTC failed to convert.
- `gps_guard_accept()` (`gps guard accept`): offset from `current_pos`/`current_utc` aged to now, then
  `acceptAlertedTime()`, then `gps_fix_cb` with that time, the normal clock path (drift envelope, v-contact).
- `time_sync_report()` for any source other than GPS (CLI `time`/`clock sync`, app, mesh) calls
  `gps_guard_clock_set_manually()`. Upstream resets only on CLI clock sets; a phone or mesh set leaves the old drift
  anchor equally wrong, and the next GPS time is then allowed the 10-minute step again, not more.

**Reference.** Servers: `apply_boot_prefs()` and `set lat`/`set lon`/`gps setloc` set it to the configured position
(upstream `getGuardReference()` in `CommonCLI.h`). Companions: none, so no fence, as upstream's companion
`NodePrefs` has no `getGuardReference()`: its lat/lon follows the GPS.

**Prefs.** `NodePrefs.gps_fence` (-1 = Kconfig default) and `gps_guard` (1), prefs.json `gps.fence` / `gps.guard`,
written only by guard builds, as upstream writes them only under `GPS_GUARD`: upstream's own keys, so the format
stays upstream's (LLD 09 §24). Not in the frozen binary layouts.

**CLI.** `gps guard [on|off|accept]`, `gps fence [<m>]`, `gps ref` in `CommonCLI::handleGpsCmd()`, upstream's replies;
over the air on a companion as upstream's `CommonGpsPrefs`. Upstream's `time force` went to a separate PR
(`eea64ffb`) and is not here.

Not run on hardware or against a spoofer. Built: T1000-E repeater and companion, T-Echo companion with the guard;
about +8 KB flash and +0.2 KB RAM on the T1000-E repeater. `distanceM()` does its trigonometry in float (the nRF52840
FPU is single precision; double took 1.5 KB more), on differences taken in double.

## 25. RAK3401 firmware on a RAK4631 core: the onboard SX1262 sleeps (2026-11-12, upstream #3613)

A RAK4631 core with a RAK13302 runs the RAK3401 1W firmware; the core's own SX1262 is powered and idles in STDBY_RC
(about 600 µA by the datasheet, upstream did not measure). `boards/nrf52840/rak3401_1watt/board_init.c` (LLD 01 §17)
does upstream's `sleepOnboardRadio()` at `POST_KERNEL`: NSS high, ANT_SW (P1.05) low, reset pulse on P1.06, wait for
BUSY (P1.14, pulled up) low within 20 ms, read the version string at 0x0320 and expect `SX1261`, release the probe
pulls, `SetSleep(0x00)` (cold, RTC off), then expect BUSY high. SPI is bit-banged on GPIO at about 100 kHz on
P1.10-P1.13, so the RAK13302's SPI1 is untouched and the order against the LoRa driver does not matter. On a real
RAK3401 the pins are unconnected: BUSY stays high, the probe gives up after 20 ms and releases every pin. With the
chip, NSS, RESET and ANT_SW stay driven (an NSS falling edge would wake it); an MCU reset releases NSS, so the chip
is found awake and put to sleep at every boot, as upstream saw. GPIO state is kept in System OFF. Log:
`onboard SX1262 (RAK4631 core): asleep`. Built; not run on a RAK4631 + RAK13302.

## 26. RAK4631 / RAK3401 1W: switched rails off at power-off (2026-11-12)

On the RAK19007 base WB_IO2 (P1.02) drives Q8 → P-FET Q7, which makes 3V3_S from 3V3; 3V3_S feeds sensor slots A-D
(pins 11/14) and IO-slot pin 6. A RAK1910 takes its VCC from 3V3_S, and slot A's IO2 is also its RESET (R28 0R). On
the RAK13302 (VD, battery variant) the module's 3V3 comes from the always-on 3V3 (R3 0R; R5 to 3V3_S is NC), but the
5 V boost U5 (SGM66051, VBAT → 5 V for the SKY66122 PA) has EN = CORE_IO2 (R28 0R; R27 to VBAT NC); the external-5 V
variant has no U5. Read from RAK's schematic images on docs.rakwireless.com. So on the RAK3401 1W the rail cannot follow
the GPS at runtime (upstream `666949fa` is RAK4631-only and opt-in for the same reason: the rail feeds every slot).

Both boards enabled the rail at boot (RAK4631 gpio-hog, RAK3401 1W `regulator-fixed` boot-on) and nothing turned it
off: `zephcore_power_off()` disables only `sensor_power`, `buzzer_enable` and the GPS rail, and nRF GPIO latches hold
through System OFF. A powered-off node kept the GPS, slot sensors and OLED on, and on the 1W the boost and, through
P0.21, the FEM. Both boards now list the pins in a `zephcore,poweroff-gpios` node (the R1 Neo's soft-power mechanism,
step 5 of the power-off, after sw0 is released): RAK4631 P1.05 (onboard RF switch supply, as upstream's
`RAK4631Board::initiateShutdown()`) then P1.02; RAK3401 1W P0.21 then P1.02 (upstream `RAK3401Board::initiateShutdown()`).
On wake the SoC resets and the hog or regulator raises them again. The binding text now names switched rails beside
latches. Upstream measured the RAK4631 cut at 29.7 → 1.30 mA in shutdown; ours is not measured. More boards: §36. Possible residue:
I2C pull-ups and the GPS UART lines from the nRF into unpowered slot modules. Built for both boards.

## 27. T-Impulse Plus GPS enable is active-LOW (2026-11-12)

A user report: no fix, and the app showed GPS mode "Not Supported". The DTS declared `GPS_EN` (P1.10) as
`GPIO_ACTIVE_HIGH`. LilyGo's T-Impulse-Plus sketches all drive it the other way: `gps_2.ino` and
`gps_certification.ino` write it LOW with the comment "GPS on", and `original_test.ino` writes LOW for on and HIGH for
off (`pin_config.h` gives only the pin number). The plain `GPS.ino` / `GPS_Full.ino` never touch the pin, so the module
runs with it floating or low, which is why those work. With active-HIGH, `gps_power_control(true)` drove P1.10 HIGH and
cut the module; the boot probe (§24) saw no NMEA in its window, cleared `gps_available`, and the sensor manager then
lists no `gps` setting, which the app reads as "no GPS". The fix is the polarity alone: `gps_power.cpp` uses logical
ACTIVE/INACTIVE throughout, so on, off and the System OFF levels follow the flag. No other GPS init is needed: the
vendor sketches only raise the RT9080 rail (P0.14, boot-on here), set GPS_EN low and open UART0 at 38400 with MCU RX
on P1.12, all of which ZephCore already did. Built; not yet run on hardware.

## 28. repeater A's 32 kHz crystal runs 276 ppm fast (2026-11-14)

The two-node clock fit (repeater A against repeater B, both rak3401_1watt on the same build i image) found the uptimes
drifting 285 ppm apart. Against each node's own Pi (NTP), repeater A's uptime runs +276 ppm and repeater B about 0. Over
build h's 54.7 h, in 4-hour windows, repeater A's rate stayed at +273 to +279 ppm through three days and nights on the
roof: not temperature-driven.

The board's devicetree leaves `k32src` at the binding default (`xtal`); Zephyr starts the LFCLK on RC and switches
to the crystal on LFCLKSTARTED, so a crystal that never started would leave the node on uncalibrated RC. Read on the
node (build `...20261114j` = build i plus `power_diag.conf`, `get pwr 6`): `lfclkstat=10001 lfclksrccopy=1`, i.e.
LFCLK running from the crystal. So the crystal circuit itself runs fast, a hardware fault of this unit (a 32.768 kHz
tuning fork is ±20 ppm; load pulling gives tens of ppm, not 276). The nRF52840 has no LFXO trim, so firmware cannot
correct the oscillator.

Effects: the uptime and the node's RTC time gain about 24 s/day; LoRa timing (TCXO) is unaffected; BLE would run
outside the declared 50 ppm sleep-clock accuracy. The two-node analysis absorbs the drift (`pairlib.ClockMap`).
repeater A was flashed back to build i the same minute.

repeater A's **radio** reference (the RAK13302's TCXO, separate from the nRF's 32 kHz crystal) is fine: on the bench
the LR2021 EVK (LM20A) measured repeater A's packets at -3,937 Hz (58 packets) and the XIAO S3's at -3,884 Hz (20,
`tt` packets), so repeater A and the XIAO agree within 53 Hz (0.06 ppm) and the LR2021 itself reads about +4.5 ppm
high (LLD 05 §15). The per-packet offset came from a test-only `fo=` field on `LBT rxend ok` lines (patch kept outside the repo, LLD 05 §15).

## 29. `gps firstfix`: the first-fix window at runtime (2026-11-15, upstream #3823 #3844)

Upstream had no limit on a periodic window before the first fix since boot; #3823 gave it one, 1 h by default
(`GPS_FIRST_FIX_TIMEOUT_MS`), settable as `gps firstfix [<n>[s|m|h|d]]` (0 = no limit, at most a day) and saved as
`gps.ffix` (-1 = build default). #3844 forwarded it on RAK4631's provider wrapper; nothing here corresponds.

Ours had the limit already, at build time: `CONFIG_ZEPHCORE_GPS_FIRST_FIX_TIMEOUT_SEC` (300 s, 30..1800), the
"first-fix phase" of `gps_acquire_window_ms()`. The port makes it a runtime value over that phase:

- `gps_first_fix_timeout_ms` is a variable, the Kconfig value its default; `gps_set_first_fix_timeout_sec()` /
  `gps_get_first_fix_timeout_sec()`, capped at `GPS_FIRST_FIX_TIMEOUT_MAX_SEC` (86400). Prefs
  `NodePrefs::gps_first_fix` (-1 = Kconfig), prefs.json `gps.ffix` (upstream's key), applied at boot before the
  duty interval (`boot_prefs.h`).
- `gps_first_fix_phase()`: the first window after enable (`!first_fix_acquired && !first_acquire_used`), and on a
  companion every window after a full power-off (`standby_powered_off`). A repeater now takes the limit for its
  first window too, instead of the fixed 5 min; with the default 300 s nothing changes, and a repeater's
  `gps firstfix` would otherwise have nothing to act on.
- 0 = no limit: `gps_arm_window_timeout()` cancels the timeout, so the window ends at a validated fix (the
  FIX_DONE path) or `gps off`. A `gps once` window is still bounded, by the Kconfig value: it is a one-shot from
  off and must end.
- A change while a first-fix window is under way re-arms it at once, counted from the window's start
  (`acq_start_ms`), as upstream compares the elapsed window time on every loop.

**Divergence kept:** upstream applies the limit until the first fix since boot, every window; ours spends the
long window once (`first_acquire_used`) and falls back to the warm 120 s window after a miss, unless the module was
powered off. The default stays 300 s, not upstream's 1 h: with a full power-off between windows each one is a cold
start, and an hour per window on a node without sky view is the battery. `gps firstfix 1h` gives upstream's.

Reply text `gps_cli_first_fix()` (UNIT-GPSCLI-007); the value uses `gps_cli_parse_period()`. Over the air on a
companion as upstream (`CommonGpsPrefs` serves both). Not built or run on hardware in this pass.

## 30. Backward corrections are slewed (2026-11-24, ADR 0013)

Trigger: two 1.18.2 reports of the app's clock hint coming back after every sync. No timekeeping code changed in
1.18.2. Every node measured on the bench ran fast against a PC disciplined to a LAN stratum-1 server (scripts and
data in a local tree): the Wio Tracker L1 +14.8 ppm at 33 °C and +18 to +19 ppm at 23 °C (a tuning-fork
crystal curve with its peak near 22 °C, read from the MCU die temperature), the XIAO ESP32-S3 +24.2 ppm awake and
+167 to +492 ppm in light sleep (LLD 13 §17). The app and CLI could only move the clock forward, so a fast clock
stayed ahead until a reboot or `clkreboot`. Upstream has the same forward-only rule; its nRF52 clock restarts at
a fixed 2024 time on every boot, which hides it there.

**Mechanism.** `helpers/ClockSlew.h` holds the wall clock as a millisecond offset from uptime plus a slew: lead,
start uptime, and a fixed rate of 1 ms removed per 12 ms (chrony's default `maxslewrate`). `set()` steps when the
target is not before the second shown, else restarts the slew from the time shown towards the target. `settle()`
folds a finished slew into the offset. `ZephyrRTCClock` keeps one under a spinlock (SNTP sets from the WiFi
thread):

- `getCurrentTime()` settles, updates the no-init backup with the time shown, and queues the hardware-RTC write
  when a slew has just finished;
- `setCurrentTime()` steps or slews; a step writes the backup and queues the chip write, a slew writes neither
  (the chip never gets a time that is still ahead);
- `resetCurrentTime()` (new, `// ZEPHCORE:` default in `RTCClock`) steps back and writes both: `clkreboot`;
- `seedCurrentTime()` is the boot step, as before. The constructor's restore uses uptime 0, as the old
  `epoch_offset` did, since it can run before the system timer.

Second resolution is unchanged for callers; a step now lands on the set second's start, where the old
seconds-only offset carried the uptime's fraction.

**Callers.** The app (`CMD_SET_DEVICE_TIME`), `time` and `clock sync` accept an earlier time unless it is before
`FIRMWARE_BUILD_EPOCH`; the CLI replies `OK - clock slewing back <n> s`. GPS, SNTP and meshtimesync call
`setCurrentTime()` unchanged and get the slew. The repeater's `timeSyncTick()` shifts neighbour and ACL times only
for a forward step and no longer resets its three rate limiters (they existed for the backward wedge). The room
server and companion still skip backward meshtimesync verdicts (`_forward_only`); lifting that is open.

**Not done.** No persistence of the remaining lead across a reboot (the backup restores the time shown). The GPS
guard compares GPS time with the time shown, not the slew target. Host tests: `tests/unit/clock_slew_tests.cpp`
(7 cases). Built: Wio Tracker L1 and RAK4631 companions, RAK4631 repeater, XIAO ESP32-S3 companion.

**Bench (2026-11-24, Wio Tracker L1 and XIAO ESP32-S3 companions over USB, a local tree).**
`time <now+60>` stepped both forward (59.1 s ahead: a step lands on the second's start). `time <now>` replied
`OK - clock slewing back 60 s`; the offset then fell at -0.08331 s/s (XIAO, rms 4 ms) and -0.08327 s/s (Wio),
against -1/12 = -0.08333, reached its final value after 718-719 s and stayed there. 4,252 (XIAO) and 1,098 (Wio)
raw readings during the slew: none lower than the one before. The Wio's samples scattered by about 0.25 s, where
the XIAO's did not (its app link was probably active and its replies broadcast to USB too). A `reboot` restored
the Wio's time from the no-init backup, 2.8 s behind (the usual loss). `time 1000` on a set clock replied
`(ERR: clock cannot go before the build day)`; `clkreboot` brought the XIAO back at 1970. A UF2 update over the
Adafruit bootloader does not keep the backup: the Wio came up at 1970 after flashing. Not run: GPS, SNTP and
meshtimesync as the source, a repeater, a hardware-RTC board.

## 31. GPS guard rejects positions off the globe (2026-12-07, upstream `2995b190`)

`GpsGuard::checkFix()` rejects a latitude beyond 90 or longitude beyond 180 degrees first (`rej coord`).
Zephyr's `gnss_nmea0183_ddmm_mmmm_to_ndeg()` checks the minutes but not the degrees, so a garbled sentence that
passes its checksum can give 99 degrees latitude. Guard builds only, as upstream. UNIT-GPSGUARD-002. Upstream's
date/time range checks (`267a4bc9`, `58798026`) need nothing here: Zephyr's NMEA parser range-checks hour, minute,
day and month, and `gnss_time_to_unix()` the month and day.

## 32. Radiacode dose-rate meter over BLE (2026-12-13)

A repeater or room server built with `boards/common/radiacode.conf` reads a Radiacode scintillation meter over BLE
and puts it in telemetry. Files:
`adapters/sensors/radiacode_proto.{c,h}` (framing, reassembly, record stream; no Zephyr, host tested) and
`adapters/sensors/ZephyrRadiacode.{c,h}` (BLE central and the read state machine). CLI `get rad`, `get rad duty`,
`set rad on|off`, `set rad duty` (`docs/CLI_commands.md`), prefs `zc.rad` / `zc.rad_int`.

**Protocol, as measured on an RC-110, firmware 4.15 (target, Oct 15 2026; boot 4.0).** Reference: the cdump
`radiacode` Python library (master, 2026-12-13); where it and the device disagree, the device wins:
- One service `e63215e5-7003-49d8-96b0-b024798fb901`, carried in the advertisement (the scan filter). Write
  characteristic `...e6` (write without response), notify `...e7`. No pairing asked for, unauthenticated.
- Request `<len32><cmd16><0><0x80|seq5>[arg32]`; the response echoes those 4 header bytes after its own length
  word. Notifications are 20 bytes at most even with a 220-byte MTU negotiated (Windows), so a reply is reassembled
  from many; the length word arrives whole in the first.
- A read is `SET_EXCHANGE 01 ff 12 ff`, `RD_VIRT_SFR 0x8024` (temperature, float) and `RD_VIRT_STRING 0x100`
  (DATA_BUF). The library's `SET_TIME` and `DEVICE_TIME` are not needed; DATA_BUF answers even without the exchange.
- Registers `CPS` 0x8020, `DR_uR_h` 0x8021 and `DS_uR` 0x8022 return retcode 0 on this firmware (one at a time and
  batched), so the dose rate comes only from DATA_BUF. Readable and unused: SiPM bias `VBIAS_mV` 0xC000 (27231),
  the meter's own alarm levels (35 / 120 uR/h, 300 / 600 counts per 10 s), `USE_nSv_h` 0.
- DATA_BUF is ~1 KB every time (990-1080 B, 50-55 notifications, 360-490 ms), whether read 5 s or 60 s after the
  last: it holds one live `RealTimeData` record first, then replayed history (eid 1 sample blocks, `DoseRateDB`,
  `RareData`). The parser runs byte by byte from the notify callback and keeps only results, no 1 KB buffer.
- Record body lengths that differ from the library: `RealTimeData` (0,0) is **16** bytes (`<ffHHHH`; the library's
  `<ffHHHB` loses the stream after the first record), `UserData` (0,4) is **6** (library 16; 9 of 9 occurrences in
  ten captured buffers parse to the last byte with 6). (0,5) keeps the library's 16, unverified. An unknown record
  or a sequence jump stops the parse for that buffer (the live record is first, so it is already taken).
- Units: dose rate x 1e4 = uSv/h, confirmed by `RareData`'s accumulated dose over its duration (0.02266 over
  8,467,992 s = 226.6 uSv = 0.0963 uSv/h average, against 0.075-0.10 live). The library's example multiplies by 1e6,
  which is uR/h. `RareData` (battery, temperature, accumulated dose) comes from two series: the live one and
  history replayed about three days old (durations 8.47 M s and 8.19 M s, battery 79-98 % and 66-73 %). In ten
  buffers read 20 s apart, two held a live record and eight only history. Every record header carries a time (10 ms
  units, against the meter's time base): live `RareData` sat within 63 s of the buffer's `RealTimeData`, history
  about 240,000 s (2.8 days) before it. So a `RareData` is taken only within `RC_RARE_LIVE_WINDOW` (10 min) of the
  real-time record, the longest duration of those; a read without one keeps the last live one. A first version took
  the longest duration of all records: right after boot it reported a 3-day-old battery (64 %) until a live record
  arrived, and after a dose reset on the meter (duration back to zero) it would never have taken a new one.

**Design.**
- Off by default; on: a read at once, then every `rad duty` seconds (default 3600; `0` = on request only). A
  telemetry request returns the last read and starts a fresh one, as `gps_request_fresh_fix()` does for the GPS:
  a BLE read takes 2-5 s, too long to hold the reply, and holding replies is not something upstream does. Reads
  start at most once per `RC_DUTY_MIN_S` (30 s), whoever asks: a read is up to ~5 s (1-4 s connect, 0.4 s DATA_BUF),
  so 10 s would keep the link up half the time and lock the meter's phone app out; the meter's own value is
  smoothed (+-15 % at background), so closer reads return the same number anyway.
- Connect per read, disconnect after: the meter takes one connection, and between reads the phone app can have it.
  The first meter heard is used; its address is kept, and a failed connect to it drops it and scans again in the
  same read. No retries beyond that: the next duty tick or request is the retry. Bounds: scan 10 s, whole read 20 s.
- Threading as the GPS manager: BLE callbacks (scan, connected, discovery, subscribe, notify) and the one
  `k_work_delayable` only post `MESH_EVENT_RADIACODE`; `radiacode_process()` on the main thread makes every host
  call (scan start/stop, `bt_conn_le_create`, discover, subscribe, write, disconnect). The notify callback feeds the
  parser, which only the BT RX thread touches while a response is pending (`rsp_active`).
- `set rad off`: no scan, connection or timer, nothing wakes the loop. Bluetooth itself is enabled at boot
  (`bt_enable`) in `radiacode.conf` builds and idles; current not measured. Builds without the fragment have none
  of this code and keep `CONFIG_BT=n`.

**Telemetry encoding.** CayenneLPP has no radiation type and carries no names: the app labels a value by its type.
Only types upstream nodes already send are used (generic sensor, analog input and percentage come from upstream's
`EnvironmentSensorManager`), so the app parses the rest of the reply. On the next free channel after the
environment sensors: dose rate uSv/h as analog input (0.01 steps, signed 2 bytes, clips at 327.67 uSv/h; the
meter's own range ends at 400 uSv/h), CPM as generic sensor (an integer: CPS would lose its decimals, and analog
CPS would clip at ~2 uSv/h on an RC-110), the meter's temperature, battery as percentage, accumulated dose in whole
uSv as generic sensor. The architect asked for uSv in 0.01 steps rather than nSv. `get rad` shows the count rate as CPM too (it showed cps
with two decimals until the architect asked for CPM); the meter gives counts per second as a float, so x60 loses nothing.
It writes the micro sign as U+00B5 in UTF-8 (asked for by the architect; the rest of the CLI is ASCII, `C` for
degrees), and the link's RSSI: an HCI Read RSSI on the connection after the data buffer, which needs
`CONFIG_BT_CTLR_CONN_RSSI` (in `radiacode.conf`). The RSSI is the connection's, not the advertisement's, because a
read to the kept address does not scan; it is missing when the read fails, so it describes the link of the last good
read. Added to see whether repeater A's 0x3E failures (2 of 5 reads there, 0 of 40 on the bench) follow a weak link.
They do not: at repeater A (RAK3401 1W, meter next to it) the good reads showed -61 to -63 dBm, a strong
link. Seven reads 12 s apart after a boot (2026-12-13 18:48 UTC): boot read 0x3E, then 0x3E, OK, 0x3E, OK, 0x3E,
OK. Every failure is `0x3e at discover` (connection created, the meter silent for the first six intervals), and
after the first two they alternate exactly; the boot read scanned, the rest went to the kept address. The bench
(RAK4631, meter on the desk, reads 30 s apart) had none in 40.

**Cause: Bluetooth advertising channel 38 next to WiFi channel 6 (2026-12-13).** Advertising channel 38 is 2426 MHz,
the edge of WiFi channel 6, and a connect request goes out on whichever advertising channel the initiator caught the
meter on; next to a WiFi transmitter on that channel the meter can miss it. With the Zephyr controller's scanner
made to skip channel 38, 8 % of the reads failed against about 45 %. Ruled out by test: the node's own LoRa
transmissions, the declared sleep clock accuracy, the spacing of the reads. Zephyr has no option for this
(`BT_LE_ADV_OPT_DISABLE_CHAN_3x` is for advertisers only). Remedies: WiFi on channel 11, which clears all three
advertising channels, or more distance from the WiFi transmitter.
`get rad` starts a read too (2026-12-13, asked for by the architect): it calls `radiacode_request_read()`, which
now says whether it queued one, and answers with the stored read plus `, reading`; the 30 s minimum applies as for
telemetry. Run on repeater A (build `...-rad-20261213e`): a `get rad` past the 30 s mark replied `, reading`, the
next one after it showed that read; one inside 30 s started none. The telemetry battery stays `percentage`: the app
names channel 1's voltage "Battery" itself, and the architect chose to keep it.

Decision (2026-12-13): no firmware change; the architect will move the meter closer to the repeater, which raises
the connect request above the neighbours at the meter. A retry on 0x3E (two more connects inside the read) and a
controller patch skipping channel 38 stay on the table if the failure rate is still high after the move. Environment permission, as every
sensor: guests do not get it.

**CPU and LoRa RX cost, measured (2026-12-13).** The architect asked whether the reader on the main thread could
cost packets. A temporary build of the bench RAK4631 repeater timed `radiacode_process()` and the notify parse
(DWT cycle counter, `CONFIG_TIMING_FUNCTIONS`), each received packet from the driver's RX callback to the main
thread's `recvRaw()` plus the ring's peak depth, and every thread's run time (`CONFIG_THREAD_RUNTIME_STATS` on the
timing functions; the counter stops in WFI, so idle sleep is not counted). The T1000-E sent a zero-hop advert every
1.5 s for 300 s, twice, after a reboot each:

| | reads on, duty 30 s | reads off |
|---|---|---|
| adverts received | 196 / 196 | 196 / 196 |
| RX callback to main thread | max 60 us, mean 59 us | max 60 us, mean 58 us |
| RX ring peak depth (of 8) | 1 | 1 |
| reads | 9 good, 1 `err: disconnected` | - |
| main thread in `radiacode_process()` | 81 calls, longest 851 us, 28.9 ms total | - |
| notify parse (BT RX thread) | longest 26 us, 6.6 ms total | - |
| BT threads (ctlr RX x2, RX WQ, TX) | 117 ms | 0 |
| system workqueue | 21 ms | 5 ms |
| main thread (all work) | 9,176 ms | 9,158 ms |

Per read that is about 3 ms of main-thread time in calls of at most 0.85 ms (the synchronous HCI commands: scan
start/stop, create connection, disconnect), and about 15 ms in the Bluetooth threads. For comparison the main
thread spends about 45 ms verifying each advert's signature. Nothing waited longer for the main thread with reads
on, and the ring never held more than one packet, so the reader costs no packets here. The LoRa DIO1 work queue
(`sx126x_dio1`) runs at the system workqueue priority (-1) and the Bluetooth threads are cooperative at -8 and -10,
so they can delay its SPI readout by their bursts; that delay was not measured, but the SX1262 holds a received
packet until it is read, and no burst approaches the airtime of the next packet. Moving the reader off the main
thread would move these few milliseconds, not remove them, and would break the rule that the Bluetooth host is
called from the main thread (AGENTS.md).

**LoRa readout behind Bluetooth, measured; priorities left alone (2026-12-13).** The architect asked whether the
Bluetooth threads could go below LoRa. Their priorities (`BT_RX_PRIO` 8, `BT_HCI_TX_PRIO` 7,
`BT_DRIVER_RX_HIGH_PRIO` 6, all `K_PRIO_COOP`) are hidden Kconfig symbols, so no fragment can set them; lowering
them, or raising `sx126x_dio1` (started at `CONFIG_SYSTEM_WORKQUEUE_PRIORITY` in `sx126x.c`), takes a Zephyr patch,
and the cooperative floor is -1, the work queue's own level. The controller's timing work runs in interrupts, above
every thread whatever the setting. Measured first: a temporary second GPIO callback on DIO1 stamped the interrupt,
and the RX callback (after the work queue's SPI readout) took the difference, split by `radiacode_busy()`. 20 min,
reads every 30 s, adverts every 1.5 s: 542 packets with no read running took 2,062 us mean, 2,085 us max; 35
during a read 2,122 us mean, 2,721 us max. Bluetooth adds at most ~0.64 ms to a readout of ~2.06 ms, against tens
of milliseconds of airtime before the next packet can end: no patch.

**The `err: disconnected` read.** One read in ten failed that way in the first measurement; in the 20 min soak
none of about 40 did. The error now carries the HCI reason and the step (`disconnected 0x08 at req 2`), so the next
one says why. The meter's own log (VS 0x0F, `TEXT_MESSAGE`, the last ~9 lines) shows `Error: S1 Data frame
corrupted!` and `S2 ...` in every session that reads DATA_BUF and in none that does not (tested from the PC); they
are the meter's complaint about its stored history and come before an orderly `disconnected by remote user`, so
they are not this failure.

**Not done.** Alerts (the architect wants telemetry first; upstream's `simple_sensor` alert DMs are the model).
Other Radiacode models and firmware. The cause of the one disconnected read. Current with `rad off`. A live mesh:
repeater A runs the fixed build since 2026-12-13 18:27 UTC with reads off; the meter is not there yet. RAM could shrink: the common BT buffers (ACL 251, L2CAP 247) are sized for the companion; a 23-byte MTU
is enough here.

**Size, RAK4631 repeater** (dev `5af043e9` as baseline, same toolchain): without the fragment 282,812 -> 282,952 B
flash (+140: two prefs keys and their sanitising), RAM unchanged at 86,748 B. With `radiacode.conf` 376,740 B
flash (+93,928) and 108,244 B RAM (+21,496), almost all of it the Bluetooth host and controller. RAK3401 1W with the
fragment: 343,868 B / 107,732 B.

**Tests.** Host: `tests/unit/radiacode_tests.cpp` (UNIT-RADIACODE-001..008) on `tests/support/radiacode_capture.h`,
real notifications captured from the meter (exchange, temperature, three DATA_BUFs: two with a live `RareData` among
history, one with history only), fed as received and
byte by byte; UNIT-LPP-005 pins the channel's bytes. Bench (RAK4631 repeater, T1000-E companion, RC-110, bench
channel 869.413 MHz): first read 3 s after `set rad on`; admin login and telemetry over LoRa returned the reading on
channel 2; a request started a read and one 8 s later carried it; a request inside 30 s started none; duty 0 made no
reads for 80 s; `set rad off` removed channel 2; with the meter held by another central the read ended
`err: no radiacode found` keeping the last reading, and the next read after release succeeded. Built: RAK4631 and
RAK3401 1W repeaters with the fragment, RAK4631 repeater without it, T1000-E companion. Not run on repeater A.

## 33. User I/O lines for `io` (2026-12-14)

`zephcore,user-io` (`dts/bindings/gpio/`) lists a board's user I/O lines, one bit each, for
`MainBoard::getGpio()/setGpio()`; the sensor role's `io` command is their only user (upstream's `MainBoard` default
is 0 / no-op, and upstream boards implement them in their board class). `ZephyrBoard` overrides both only when the
node exists; a `SYS_INIT` puts outputs inactive and inputs configured at boot in every role. Output bits are kept
as written, inputs read live, as upstream's HT-CT62. No board in the tree has the node yet (the upstream boards with
user I/O are not ZephCore boards). Tested on the T1000-E with a scratch overlay (LED out, button in).

## 34. `zephcore_loads_off()` (2026-12-22)

Steps 1-3 of `zephcore_power_off()` (UI hook, GPS/sensor/buzzer rails, LoRa in reset) are their own function, for the
servers' hibernate, where the SoC stays on. It now also holds `lora1` in reset: the forwarder's second radio was left
as it was on a power-off. Hibernate calls `gps_ensure_power_state(false)` first, which releases the GPS UART: its armed receiver
keeps HFCLK on, which does not matter in System OFF but does here.

## 35. Boot and peripheral fixes (2026-12-24, audit 05 items 3.30 to 3.35)

- **Identity without entropy (3.30).** With no working entropy source the node reboots (`cryptoPanicReboot()`)
  instead of making a key; section 38.
- **`start gdfu` and the GPS (3.31).** The early boot path called `gps_ensure_power_state(false)`, which returns at once while the
  GPS is not known yet. `gps_park()` brings the device up first, as the KISS and observer roles do.
- **`oled_power.c` removed (3.32).** `oled_sleep()` wrote "display off" to 0x3D on `i2c0` on every board without the display UI. It was
  made for the Wio Tracker L1 before that board had one. Every board with a panel in its devicetree now builds the display UI,
  which blanks it, so the only effect left was a write to an unidentified address.
- **Crash record on ESP32 (3.33).** The record was in `__noinit` RAM, which the ESP32 bootloader may reuse. `helpers/reset_ram.h`
  (`ZC_RESET_RAM`) now holds the rule the clock backup and the GDFU request each had a copy of: RTC slow memory on ESP32. On
  Xtensa, pc and lr come from the interrupted frame (`xtensa_asm2_context.h`), checked with `xtensa_is_frame_pointer_valid()`;
  a0 carries the window size in its top two bits, which are replaced by those of the pc.
- **Sensors read by two threads (3.34).** `env_sensor_read()` takes a mutex: the button UI's Sensors page reads on the work queue,
  telemetry on the main thread, and a driver keeps one sample between fetch and get.
- **Left: keypad polling (3.35).** `stc8h_keypad.c` reads the ThinkNode M9's keypad every 40 ms although it has an interrupt line.
  The line has never been confirmed on hardware, the board is not released, and the keypad is its only input, so the poll stays until
  an M9 is on the bench: then drop it when `irq-gpios` is set.

None of this was run on hardware.

## 36. Power-off rails on six more boards, battery scale (2026-12-24, audit 05 items 3.40 and 3.41)

**Rails.** The same latch problem as §26. A board now lists a pin in `zephcore,poweroff-gpios` where upstream (`upstream/dev`
24dd9dcc) drops it in its shutdown path:

| Board | Pin | Upstream |
|---|---|---|
| GAT562 30S | P1.05 radio supply | `shutdownPeripherals()` |
| T-Echo | P0.12 peripheral rail | `shutdownPeripherals()`; P1.05 and the TCXO enable stay on there too |
| Heltec T096 | P0.30 FEM supply, P0.26 Vext | `variant_shutdown()`; Vext also by the display's `turnOff()` |
| Heltec T1 | P0.13 panel supply (active low) | the display's `turnOff()` releases `periph_power` |
| Heltec T114 | P0.03 panel supply (active low) | `ST7789Display::turnOff()`; not in the audit's list |
| Wio Tracker L1 Pro 1W | P0.14 radio and PA supply | `shutdownPeripherals()` |

`display.c` turns the panel supply on once and never off (`panel_vdd_enable()`), so the display hook does not cover it. The wake
button of all six has the nRF's own pull-up and does not depend on the rail.

Left as they are:

- **T-Impulse Plus** (P0.14, RT9080): upstream drops it, but with its button disabled. Our wake source is the TTP223 touch chip, with
  no pull in the nRF; if the chip hangs on that rail, the board could not be woken, or would wake at once. Needs the schematic or a try.
- **MeshTracker X1**: upstream's pins (P1.07, the ADC divider, the GPS lines) already go off; the RTC rail stays on on purpose, the
  flash rail feeds only the sleeping flash.
- **WisMesh Tag, ThinkNode M1, M3 and M6, both ProMicros**: upstream leaves these rails on too. Needs a current measurement.

**Battery scale.** 6259 (3600 x 1.73 x 1.005) on the RAK3401 1W and GAT562 came from a calculation in d37b4010, which took upstream's
constant for a 3.0 V reference formula. Upstream never calls `analogReference()` on these boards, so its scale is on the same 3.6 V
full scale as ours, and its 1.187 is a calibration, not a reference ratio. The one measured board of this circuit, the WisMesh Tag,
reads right at 5973: 6259 was 4.7 % high there. Both boards now have upstream's value: 6161 (as our RAK4631) and 6232 (ratio 1.75). 6161
may still read a little high; `set adc.multiplier target <mv>` calibrates a unit.

Built for all of them; neither the off-current nor the voltage was measured on a board.

## 37. LoRa SPI at 8 MHz on the RAK4631 and GAT562; native Linux GPIO (2026-12-24, audit 05 items 4.6 and 4.10)

- **SPI.** Zephyr's `rak4630.dtsi` runs the radio's bus at 1 MHz on the driver without DMA (`nordic,nrf-spi`), and the GAT562 had copied it.
  A 255-byte packet takes 2 ms on the wire, with an interrupt per byte. Both now use `nordic,nrf-spim` at 8 MHz (0.26 ms), as all other
  nRF52 boards except the Ikoka Nano (8 MHz, no DMA). The WisMesh Tag, built around the same RAK4630 circuit, already ran at 8 MHz.
  RAK4631 tested 2026-12-24: 40 of 40 packets byte-exact, messages both ways (audit 05 section 8); GAT562 not. The forwarder's second radio (RAK13300, `spi2`) stays at 1 MHz.
- **Native Linux outputs** were requested low and then set in a second call, so an active-low line (reset, chip select) pulsed. The
  level now goes in the request (`GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES`). Checked with a fake `ioctl`: one call, right value.
- **Native Linux pins.** The presets said 64 pins and the driver tracked 64, but a Zephyr port mask has 32 bits: the loops shifted by 32
  and more. Driver and presets now say 32; the presets use lines up to 25.
  The Femtofox preset builds and starts on an x86-64 host without a radio; not run on an SBC.
- **Left:** edges are still polled every 1 ms. Doing it without polling needs a host thread that raises a simulated
  interrupt (the TODO in the driver).

## 38. A stuck hardware RNG does not make an identity (2026-12-27)

`mixIdentitySeed()` counts a 64-byte draw as an entropy source only if the call succeeded and the draw holds at least 32
distinct byte values (`draw_ok()`; 64 uniform bytes hold 56.7 on average). One working source, either draw or the
two-clock beat, is enough; with none the node reboots instead of making a key. The report lines of stages 1 and 5 end
in PASS or FAIL. Host tests: `tests/unit/identity_seed_tests.cpp`.

## 39. Wio Tracker L1 Pro 1W: SX1262 output capped at 12 dBm (2026-12-27, upstream `f312df71`)

The board shipped with the 22 dBm default since 2026-09-16, because MeshCore and Meshtastic did the same and neither named a PA input
limit. There is one. Seeed's Wio-SX1262-1W module datasheet, note under figure 7 (printed page 8): 12 is the recommended maximum
setting, and above 15 the risk of damaging the module is extremely high. Its rated 30 dBm is reached at 15 (figure 3).

- **Now** `CONFIG_ZEPHCORE_DEFAULT_TX_POWER_DBM` and `CONFIG_ZEPHCORE_MAX_TX_POWER_DBM` are 12. The cap also acts on saved settings
  (`sanitizeNodePrefs()`) and in the radio adapter, so a node updated with 22 stored transmits at 12.
- **Output.** Measured on this board by a third party (MeshCore PR 4108, 30 dB attenuator and tinySA): 2 gives 20.1 dBm, 5 23.1, 9 26.1, 12
  28.1. The datasheet's figure 7 reads about 0.5 dB higher.
- **Upstream caps at 2** (about 100 mW), chosen before anything was measured, and refuses more. We follow the module maker's number.
- **The rest of the upstream change was already here:** the P0.14 rail stays on until power-off and P0.29 (VDET) is not driven.
- **Not checked on hardware;** we have no such board. The module is specified for 902-928 MHz only.

## 40. The app's own telemetry read no longer wakes the GPS (2026-12-30, GH #142)

`appendSelfTelemetry()` called `gps_request_fresh_fix()` for every caller, so an app that reads the node's sensors when its
screen opens started an acquire window each time, whatever `gps period` said (reported with 24 h).

- **Now** the wake is in `CompanionMesh::onContactRequest()`: only a telemetry request from another node that is allowed the position
  wakes the GPS. The app's self request (`CMD_SEND_TELEMETRY_REQ`, 4 bytes) and the v-contact's telemetry return the last fix.
- **Why the split.** The wake is there to find a node from afar. The app has `gps sync` and `gps once` when a new fix is wanted.
- **Upstream** (`dev` c8729fc9) never wakes the GPS for telemetry: `EnvironmentSensorManager::querySensors()` adds the stored position.
  The wake for mesh requests, on every role, stays as our addition.
- **Found by reading the code;** not run on hardware.
