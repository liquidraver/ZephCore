<!-- Published copy of the maintainer's working notes for this area; local bench details removed. -->
# LLD 13 — Power management (ESP32 light sleep first)

Status: **Pass A, 2026-09-26** (awaiting the architect's decisions in §9). Base: `187a440` on `dev`, Zephyr pin
`3e7672a71bd`. Sources: my own read of the ZephCore PM code, the patched SX126x HAL, Zephyr `subsys/pm`,
`soc/espressif/common/power.c`, `drivers/gpio/gpio_esp32.c`, the BT/WiFi drivers, and hal_espressif
(`sleep_modes.c`, `sleep_gpio.c`, `bt.c`, `pm_impl_zephyr.c`). One throw-away build to settle init order:
a local tree (Heltec V3 repeater, `--sysbuild`, pinned epoch). No hardware was touched in Pass A.

Confidence tags used below: **[code]** = follows from code I read, no inference; **[build]** = read from a built
ELF/DT; **[infer]** = my reading of hardware behaviour, needs a bench check before anyone relies on it.

## 1. Scope

| # | Area | Files |
|---|---|---|
| 1 | ESP32 light sleep as shipped | `boards/common/pm_esp32.{conf,overlay}`, `helpers/pm_esp32_console.c`, `helpers/pm_sleep_guard.h` + its 5 users, the d7cc4cb notifier in patch 0003 (`sx126x_hal.c`), `cmake/zephcore_board.cmake` (`light_sleep` capability), the 5 `zephcore.yml` that declare it |
| 2 | Non-RTC DIO1 boards | `xiao_esp32s3` (DIO1 GPIO39), `station_g2` (GPIO48), `thinknode_m9` (LR1110 IRQ GPIO42) |
| 3 | Companion light sleep | `drivers/bluetooth/hci/hci_esp32.c`, hal `components/bt/controller/esp32c3/bt.c` (C3/S3 controller) |
| 4 | nRF52 / nRF54L / STM32WL phases 0-3 | `prj.conf`, `adapters/gps/gps_power.cpp`, `ZephyrGPSManager.cpp`, `stm32wl_common.conf`, board DTS |

**Non-scope:** the radio's own sleep (deliberately never suspended, see the maintainer's notes), C3/C6
and classic-ESP32 light sleep (one line each in §5), MG24.

## 2. How ESP32 light sleep actually runs today (mechanism walk)

1. **Selection.** `CMakeLists.txt:193` adds `pm_esp32.conf` (and the auto-paired overlay) to **repeater** builds of
   boards whose `zephcore.yml` has `light_sleep: true`: Heltec V3, V4, V4.3, Wireless Tracker, Wireless Tracker V2
   (and, since 2026-10-10, the XIAO ESP32-S3 and the Station G2: §15).
   Every S3 repeater also carries `wifi_ota.conf`, so `CONFIG_WIFI=y` [build].
2. **Idle entry.** `kernel/idle.c:51` locks IRQs and calls `pm_system_suspend()`. The default policy picks
   `PM_STATE_STANDBY` when the next kernel timeout is ≥ `min-residency-us` (1000 µs, `esp32s3_common.dtsi:57`)
   and no `zc_pm_block_sleep()` lock is held.
3. **Notifiers, entry side** (`pm.c:247`, IRQs still locked): `pm_esp32_console.c` flushes uart0.
4. **`pm_state_set()`** (`power.c`): programs the RTC-timer wake from the kernel deadline, runs
   `esp32_sleep_gpio_prepare()` (holds every pin flagged `ESP32_GPIO_SLEEP_HOLD_EN`), then `esp_light_sleep_start()`.
   Inside the HAL: EXT1 pins are routed to the RTC mux (`ext1_wakeup_prepare`, `sleep_modes.c:2181`), the USB
   Serial/JTAG pad is disabled (`sleep_modes.c:667`), and **every pad switches to its sleep configuration**.
5. **Exit.** `pm_state_exit_post_ops()` releases the holds and **re-enables interrupts** (`power.c`, `rsil a2, 0`),
   then `sys_clock_idle_exit()`, then the exit notifiers (`pm.c:131`): the d7cc4cb SX126x notifier runs here, with
   IRQs already on. **Order as of the pins of 2026-09-26 to 2026-10-06. Since the 2026-10-10 pin the notifiers
   run before `sys_clock_idle_exit()`, and since the 2026-10-22 pin `post_ops` no longer re-enables interrupts:
   the idle thread does, after `pm_system_resume()` returns. Section 14.**
6. **Wake sources in play:** RTC timer (kernel deadline), EXT1 (whatever pins won the EXT1 configuration, see F-1),
   and the "GPIO" trigger, which `&gpio0 { wakeup-source; }` switches on at boot
   (`gpio_esp32_pm_action` RESUME from `pm_device_driver_init`, `device.c:425` → `esp_sleep_enable_gpio_wakeup()`),
   but which no pin actually uses (no pin has its `wakeup_enable` bit set).
7. **Locks** (`pm_sleep_guard.h`, refcounted `PM_STATE_STANDBY` policy lock): boot window (10 min), each transmit
   (`LoRaRadio.cpp:709` → wait-thread RAII release), GPS while ACQUIRING, WiFi OTA session, WiFi station (permanent;
   since 2026-10-09 only until its client's session is up, §12).
   All five are correct as written; no finding against the users themselves.

## 3. Findings

### F-1 — DIO1 is not a wake source on any allowlisted board (since 1.17.1) [code][build]

The S3 EXT1 unit has **one** trigger polarity for all its pins: `esp_sleep_enable_ext1_wakeup_io()` returns
`ESP_ERR_NOT_ALLOWED` when a new pin's polarity differs from the pins already armed (`sleep_modes.c:2108`, under
`!SOC_PM_SUPPORT_EXT1_WAKEUP_MODE_PER_PIN`, which the S3 does not define). `gpio_esp32_config()` then logs
`Pin %d wakeup polarity conflicts with other EXT1 pins` and moves on (`gpio_esp32.c:273-278`).

`pm_esp32.overlay:103` (commit `7bfee29`, in every tag since 1.17.1) gives `&button0` `GPIO_INT_WAKEUP` with
`GPIO_ACTIVE_LOW` → EXT1 ANY_LOW. Patch 0003 gives DIO1 `GPIO_INT_WAKEUP`, active-high → ANY_HIGH. Both are armed
at POST_KERNEL priority 90 (`INPUT_INIT_PRIORITY` = `LORA_INIT_PRIORITY` = 90), ordered by DT ordinal. In the V3
repeater ELF, `__init___device_dts_ord_9` (`/buttons`, gpio-keys, button flags `0x51`) precedes
`__init___device_dts_ord_122` (`/soc/spi@60024000/modem@0`, DIO1 flags `0x20`). **The button wins; DIO1 is refused.**
All five boards share the override and the same ordering pattern (gpio-keys at a root node, radio deep under
`spi2`). Release repeaters have no `CONFIG_LOG`, so the warning is invisible.

What the node does instead **[infer]**: it wakes only on the RTC timer (kernel deadlines) and the button. The
d7cc4cb exit notifier samples DIO1 on every wake, so a pending IRQ is serviced at the next wake of any kind: RX
degrades into polling.
- rxduty 1: the DC watchdog (`sx126x.c:1022`, ≥ 250 ms, re-arming) wakes the SoC ~4×/s. A packet waits up to
  250 ms, and after RX_DONE the chip sits in STBY_RC (duty-cycle mode) until serviced.
- rxduty 0 (the default, `NodePrefs.h:482`): no periodic radio timer. The SoC wakes on main-loop deadlines
  (seconds apart; the T1000-E repeater baseline was 0.08 loop wakes/s). A continuous-RX chip that receives a
  second packet before the host reads the first very likely overwrites it.

This is consistent with the field report (sent counters fine after d7cc4cb): TX holds a lock, so TX-side counters
never exposed it. Nobody has measured RX PDR on a sleeping Heltec.

### F-2 — The button pad is left on the RTC mux after every sleep [code][infer]

Once the button owns EXT1, `ext1_wakeup_prepare()` routes GPIO0 to the RTC IO mux before **every** sleep and nothing
routes it back: the d7cc4cb notifier restores DIO1 only (and on these boards DIO1 was never routed, per F-1).
Espressif's own EXT1 warning (the one d7cc4cb cites) says the pad cannot be used as a digital GPIO until
`rtc_gpio_deinit()`. So after the first sleep, gpio-keys very likely sees no edges: the button can wake the SoC, but
the press never reaches the UI. `7bfee29`'s stated goal ("press it and the display lights") probably never worked.

### F-3 — Every unheld pad floats during light sleep, RTC or not; the hold comments explain the wrong mechanism [code]

`gpio_esp32_sys_init()` under `CONFIG_PM` (`gpio_esp32.c:585,590`) and the HAL's `esp_sleep_startup_init()`
(`sleep_gpio.c:403-409`, `PM_SLP_DISABLE_GPIO=y` in our builds) call `esp_sleep_config_gpio_isolate()` +
`esp_sleep_enable_gpio_switch(true)`: every pad's **sleep** configuration is input-off, output-off, no pulls, and
the hardware switches to it on sleep entry. Only a hold overrides that. The domain of the pad does not matter.

The shipped comments say otherwise. `pm_esp32.overlay:44-56` attributes pad loss to RTC_PERIPH powering down, and
`heltec_wifi_lora32_v4_procpu.dts:225-233` concludes that CPS on GPIO46 "sits in VDD3P3_CPU, which stays powered"
and needs no hold. Both are wrong, and the premise is also false: RTC_PERIPH is **on** in every sleep, because
`&gpio0 wakeup-source` sets `RTC_GPIO_TRIG_EN` at boot and `sleep_modes.c:2840-2843` then forces RTC_PERIPH ON. The
hold remedy on NSS/RESET/CSD/CTX is right; it is right for a different reason, and the reason decides which other
pins need it.

Outputs on allowlisted boards that carry no hold today (effect depends on external pulls I cannot see) **[infer]**:

| Pin | Boards | Why it may matter while the radio listens through a sleep |
|---|---|---|
| VFEM_Ctrl GPIO7 (FEM supply regulator enable) | V4, V4.3, WTv2 | If the load switch has a pull-down, the FEM loses power every sleep: RX through an unpowered FEM |
| CPS GPIO46 | V4 | TX select; floating is probably benign (RX = low) |
| Vext GPIO36 / GPIO3 (display/GPS rail) | V3, V4, V4.3, WT | Display rail may glitch; GPS loses hot-start state |
| OLED/TFT reset, LEDs, ADC-ctrl GPIO37 | various | Cosmetic / tiny leakage |

`ESP32_GPIO_SLEEP_HOLD_EN` is acted on only under `CONFIG_PM` (`gpio_esp32.c:311-314`), so adding it to a board's
DTS is inert on every non-PM build. That makes board-owned holds cheap (C-3).

### F-4 — The USB Serial/JTAG device detaches on every sleep [code][infer]

The S3 lacks `SOC_USB_SERIAL_JTAG_SUPPORT_LIGHT_SLEEP`, so `misc_modules_sleep_prepare()` disables the USJ pad and
clock on every light sleep (`sleep_modes.c:667-670`) and restores them on wake. Removing the pad drops the D+ pull-up:
the host sees a detach per sleep and an attach per wake, and enumeration starts over each time. On V4, V4.3, WTv2
(and the XIAO/G2 if they join), a repeater powered from a PC or a Pi does not just lose its console after the boot
window; it churns USB attach/detach events indefinitely. The "connecting a terminal resets the board and re-arms the
window" escape (`pm_esp32_console.c:25-29`) holds only for V3 (CP2102 bridge, DTR→EN); opening a USJ port does not
reset the S3.

### F-5 — Unknown: does the WiFi blob hold a PM lock in NULL mode? [code][open]

`esp32_wifi_dev_init()` starts WiFi at boot in `ESP32_WIFI_MODE_NULL` and sets modem power-save
(`esp_wifi_drv.c:1958-2003`). The blob takes its modem lock through `wifi_apb80m_request()` (`wifi_init.c:548`),
which on Zephyr is `pm_policy_state_all_lock_get()` (`pm_impl_zephyr.c:64-80`). If the blob holds it in NULL mode,
**no S3 repeater has ever light-slept**, and F-1 to F-4 are latent. The code does not answer this; a sleep counter
or a meter does (C-6, first step of §8).

### F-6 — The companion premise is out of date; the real blocker is the esp_timer wake [code]

`pm_esp32.conf:42-47` and `CMakeLists.txt:186-188` say the Espressif HCI takes no PM locks. The HCI shim indeed takes
none, but on current Zephyr the C3/S3 controller does: with `ESP32_BT_CTRL_MODEM_SLEEP` (default y under
`PM && TICKLESS_KERNEL`, `Kconfig.esp32:879`) `bt.c` releases its `esp_pm` lock between BLE events
(`btdm_sleep_enter_phase2_wrapper`, `bt.c:1233`) and re-takes it from an **esp_timer** (`btSlp`, `bt.c:1225`), and
those locks map to `pm_policy_state_all_lock_get/put`. The gap: Zephyr's `power.c` bounds light sleep by the
**kernel** deadline only; nothing consults `esp_timer_get_next_alarm_for_wake_up()` (IDF does, in
`esp_pm/pm_impl.c:867`, which Zephyr does not build). The systimer alarm behind esp_timer does not wake the SoC, so
the controller would miss the next connection event. Zephyr has a slot for exactly this:
`CONFIG_PM_CUSTOM_TICKS_HOOK` + `pm_policy_next_custom_ticks()` (`pm.c:180`). Further costs: main XTAL stays powered
in sleep (`ESP32_BT_CTRL_MAIN_XTAL_PU_DURING_LIGHT_SLEEP`), USB companions (OTG CDC) cannot sleep while enumerated,
WiFi companions hold a lock anyway, and the UI (display, joystick) would need its own locks.

### F-7 — The d7cc4cb notifier: correct, but inert on the boards it was written for [code]

Correct as code: `rtc_gpio_hold_dis` + `rtc_gpio_deinit` are no-ops on a pad that was never routed; the level-gated
kick is safe (one static device, `k_work_submit` idempotent). But because of F-1, DIO1 is never on the RTC mux on
the allowlisted boards: the restore half does nothing, and the level-kick half is what makes F-1 a latency problem
rather than a deaf node. Minor: its comment says it "may be in the waking ISR"; on this platform it runs in the idle
thread after `post_ops` has re-enabled IRQs. Two design limits for later: it only covers DIO1 (not the button, F-2)
and only the SX126x HAL (LR11xx/LR20xx have nothing).

### F-8 — Stale or wrong text [code]

- `pm_esp32_console.c:35`: DIO1 wake is attributed to `patches/zephyr/0012` (retired; it is 0003).
- `pm_esp32.conf:4,28,58-76`: "the allowlist block/regex in CMakeLists.txt": since the restructure it is the
  `light_sleep` capability in `zephcore.yml`.
- `pm_esp32.conf:92-97` check list: check (1) watches for "not wakeup capable". On the allowlisted boards the fatal
  line is the polarity conflict (F-1), which the list does not mention.
- `pm_esp32.overlay:44-56`, V4 DTS `225-233`: the RTC_PERIPH explanation (F-3).
- `pm_esp32.conf:42-47`, `CMakeLists.txt:186-188`: "HCI takes no pm_policy locks" (F-6).

### F-9 — Things that changed underneath the feature with the Zephyr main bump [code][build]

- `ESP32_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP=y` is now the default: the CPU domain powers down in every light sleep,
  with hardware context retention (plus `RESTORE_CACHE_TAGMEM`). Lower sleep current, longer wake path, never run on
  our hardware.
- `SOC_ESP32_PM_SLEEP_STATS` (new, `pmstats.c`) logs one line per sleep window and exposes
  `esp32_sleep_stats_get()`. It depends on `LOG`, so release builds cannot use it; the getter could still back a
  CLI line if we select the option in debug builds only.
- `power.c` gained a second "Sleep skipped" message (counter driver missing). The `&rtc_timer` wakeup-source
  requirement is unchanged and correctly satisfied (`counter_esp32_rtc.c:313` defines a PM device).

### Answers to the three checks `pm_esp32.conf` says were never run

No Heltec is on the bench, so none can be run on an allowlisted board. What can be said without one:
1. *No "not wakeup capable" at boot*: that line will be absent, but `Pin 14 wakeup polarity conflicts with other
   EXT1 pins` will be present (F-1), with the same meaning: DIO1 does not wake the node.
2. *The node still receives*: yes, but by polling (F-1); PDR and latency are unmeasured.
3. *Current*: unmeasured, and possibly identical to `CONFIG_PM=n` if F-5 holds.
On the XIAO all three become runnable once C-2 lands; §8 is written that way.

## 4. Non-RTC DIO1 boards (scope item 2)

The mechanism that works on any pad: ESP-IDF's **GPIO wake** (`gpio_wakeup_enable()`, compiled into our S3 builds,
`esp_driver_gpio/src/gpio.c`, hal CMake line 351/365). It needs a **level** trigger on the pin, the pin's
`wakeup_enable` bit, the pad's sleep-select disabled so its input stays live, and `ESP_SLEEP_WAKEUP_GPIO` (already
on via `&gpio0 wakeup-source`). For RTC pads IDF also arms the RTC GPIO wake; calling the IDF function gets both.
It works for light sleep only, which is all we use. An SX126x DIO1 stays high until `ClearIrqStatus`, so a
level-high wake fits the radio. A level trigger left enabled on the CPU interrupt would storm, because IRQs come back
on before the exit notifiers run (§2 step 5). The pin's CPU interrupt therefore has to be masked while it is in
level mode, and the missed edge re-injected after wake (the S3 GPIO block has `status_w1ts` for exactly that).

| Board | Wake pins | Pins needing a hold | Verdict |
|---|---|---|---|
| **xiao_esp32s3** | DIO1 GPIO39 (high), button GPIO21 (low) | NSS GPIO41, RESET GPIO42, **RXEN GPIO38** (MCU-driven RF switch: floating = RX path undefined while the radio listens) | Feasible, on the bench. USJ console (F-4). 8 MB octal PSRAM: the HAL's flash/PSRAM CS leakage workarounds default on (`hal Kconfig:332-354`), low risk, verify |
| **station_g2** | DIO1 GPIO48 (high), button GPIO38 (high) | NSS GPIO11, RESET GPIO21 (RTC pads) | Clean: no MCU-driven FEM pins (DIO2 switch). No unit on the bench: build-only |
| **thinknode_m9** | LR1110 IRQ GPIO42 | NSS GPIO39 (shared SPI2), TFT CS GPIO16, SD-CS | Defer: the LR11xx driver has no ESP32 PM support, an NSS edge kills the LR11xx duty cycle, handheld with a keypad, unreleased |

C3/C6/classic in one line each: classic ESP32 also has GPIO wake on any pin (T-Beam; DRAM-tight, simple boot);
the C3 has GPIO wake for its pins; C6 `lilygo_tlora_c6` needs the LP IO path (DIO1 GPIO23 is outside it). None of
them is in this pass.

## 5. Companion light sleep (scope item 3)

Possible in principle for **BLE-only S3 companions**, not today. Needed, in order: (1) a
`pm_policy_next_custom_ticks()` returning the next esp_timer alarm (F-6), (2) `CONFIG_PM` in companion builds with
the controller's modem sleep, (3) a lock whenever USB CDC is configured, and around UI activity (display on,
joystick), (4) the C-2 wake helper (DIO1 + buttons/joystick), (5) BLE stability proof: connection-event misses,
reconnect after long idle, bonding (the `ble_*` bench tools and the USB dongle exist). WiFi companions stay out
(lock held). The prize is unknown: an 80 MHz S3 idles in the tens of mA, a light-sleeping one with XTAL powered
sits around 1 mA plus a wake per connection interval. The phone's connection interval decides where between those a
connected companion lands. Worth a measured spike, not a feature, before anything else.

## 6. nRF52 / nRF54L / STM32WL (scope item 4)

| Phase | Content | Status |
|---|---|---|
| 0 | `PM_DEVICE=y`, `SYSTEM_MANAGED=n`, one-time GNSS RESUME | **Done, committed** (`prj.conf:48-49`, `ZephyrGPSManager.cpp:699`) |
| 1 | Suspend the GNSS UARTE in standby/off | **Done, committed** (`gps_power.cpp:407-447`, patch 0010 bounds the RXTO wait). Gate: GNSS on an `nrf-uarte` bus **and** GPS power control. RAK4631 now qualifies: its GNSS moved to uart1, which is `nrf-uarte` (memory still says excluded, stale). The PPK2 before/after was never taken |
| 2 | QSPI flash deep power-down | **Not done.** `nrf_qspi_nor.c:1239/1360` enters DPD on SUSPEND; nothing suspends it. Boards with `has-dpd`: all 8 with `/ext` (Wio L1, Wio L1 1W, T-Echo, T-Impulse Plus, MeshTracker X1, SenseCAP Solar, ThinkNode M1, XIAO nRF52840). µA-class (standby vs DPD) against a mA-class radio: not worth the risk around `/ext`. Since 2026-09-27 the flash is deferred-init (LLD 09 §18): servers never initialise it, so its pins stay at reset state; still standby, not measured |
| 3 | Per-platform `CONFIG_PM` | ESP32: this document. STM32WL stop2: not started; needs the LPTIM system timer (`CORTEX_M_SYSTICK=y` today stops in STOP), console RX loss like ESP32, RAM at the limit, no LoRa-E5 on the bench. MG24: not started |

Dead code under `CONFIG_PM_DEVICE` (upstream drivers, compiled, never invoked): `sx126x_pm_action` (by design),
`qspi_nor_pm_action`, `bt_esp32_pm_action` SUSPEND (only `SYSTEM_MANAGED` calls it), gpio-keys PM. None of it is
ZephCore code except `sx126x_pm_action`, which is documented as dead on purpose.

**"Can the nRF light-sleep more?"** No. Neither nRF52840 nor nRF54L15 has a Zephyr power state
(`grep power-states dts/arm/nordic` is empty on this pin). System ON idle (WFI, tickless RTC/GRTC) is already the
floor at a few µA, and System OFF loses RAM and the listening radio. What is left is peripherals:
- DC/DC: already on for every nRF52 board (`regulator-initial-mode = 1` on reg1 in all 24 nRF52 board digests).
- **nRF54L console UARTE**: the XIAO nRF54L15 repeater consoles on `uart20`, interrupt-driven, so its RX is armed
  24/7 and very likely holds the high-frequency clock (the same class of leak Phase 1 fixed for GNSS on nRF52).
  Measure first; the fix would be a console window like the ESP32 one, at the cost of the probe-UART CLI.
- GPS, display, LEDs, buzzer: already gated.
- The radio dominates: rxduty (off by default) is the real nRF lever, and it is a policy question, not PM.

## 7. Candidates

Ordered by what I would do first. Each says what it fixes, cost, and how it is verified.

**C-1 — Field safety: stop shipping a DIO1-less light sleep.** Fixes F-1/F-2 in released repeaters now.
- (a) Drop `GPIO_INT_WAKEUP` from `&button0` in `pm_esp32.overlay`. DIO1 then wins EXT1 and the d7cc4cb restore
  becomes load-bearing as designed; the button no longer wakes the node (as before 1.17.1). One line. Still rides on
  unvalidated F-3/F-5 territory.
- (b) Remove `light_sleep: true` from the five `zephcore.yml` until C-2/C-3 are validated. Field repeaters stop
  sleeping (+tens of mA; that is roughly what they drew before 1.16.8) and receive correctly. `pm_esp32.conf` stays
  passable by hand.
- *Recommendation: (b).* Nothing in this path has been validated on hardware, and a node that receives by polling is
  worse on a mesh than one that draws more. Re-declare after §8 passes, ideally with a Heltec on the bench.

**C-2 — One digital-GPIO wake mechanism for every S3 PM board.** Fixes F-1, F-2, F-7's limits; enables the XIAO/G2.
DT-driven wake list = `lora0` `dio1-gpios` (or `irq-gpios` for LR11xx/LR20xx) + `sw0`. On state entry (IRQs
locked): mask the pin's CPU interrupt, `gpio_wakeup_enable(pin, active level)`. On state exit: `gpio_wakeup_disable`,
restore the saved interrupt type, clear status, unmask, and if the pin is at its active level set its bit in
`status_w1ts` so the normal driver ISR runs the normal callbacks (`dio1_isr`, gpio-keys). EXT1 is no longer used:
patch 0003 stops passing `GPIO_INT_WAKEUP` on DIO1 on ESP32 and loses the d7cc4cb EXT1 restore (its level-kick
becomes the generic re-inject), and `&button0` loses its flag.
- Placement A (recommended): ZephCore `helpers/pm_esp32_wake.c`, compiled with `pm_esp32_console.c`. No new
  Zephyr patch, radio-agnostic, button included.
- Placement B: a new Zephyr patch 0019 owning `gpio_esp32.c` + `power.c`, doing the swap in
  `esp32_sleep_gpio_prepare/restore` (before IRQs come back, so no masking trick). Cleaner timing, upstreamable, one
  more patch to carry across bumps.

**C-3 — Board-owned sleep holds, correct explanation.** Fixes F-3. Put `ESP32_GPIO_SLEEP_HOLD_EN` in each board's
DTS/overlay (inert without PM) instead of the Heltec-only shared overlay, which keeps only `&rtc_timer` and
`&gpio0 wakeup-source`. Add: NSS/RESET everywhere, VFEM_Ctrl GPIO7 (V4/V4.3/WTv2), CPS GPIO46 (V4), XIAO
NSS/RESET/RXEN, G2 NSS/RESET; Vext per board if the display should survive a sleep. Rewrite the overlay and V4
comments to the isolation mechanism.

**C-4 — XIAO ESP32-S3 joins after validation; G2 buildable, undeclared; M9 deferred.** `light_sleep: true` on the
XIAO only after §8 passes on the bench unit.

**C-5 — Console reachability.**
- (a) A button press re-opens the console window (takes the boot-window lock again for `ZEPHCORE_PM_BOOT_AWAKE_MS`).
  Needs C-2. Fixes the "power-cycle to reach the CLI" limit on USJ boards.
- (b) `set lightsleep on|off` (persisted, default on) + `get lightsleep`: operators of mains-powered repeaters turn
  it off and get a stable USB device (F-4). Needs the `docs/CLI_commands.md` sync.
- (c) UART wake on V3's uart0. Low value, skip.

**C-6 — On-target sleep visibility: `get pm`.** Counters kept by the C-2 notifier: sleeps entered, sleep %, wakes by
cause (timer / GPIO per wake pin), last HAL reject. Tells us F-5, and whether a board sleeps at all, without a debug
build or a meter. ZephCore-only CLI line, doc sync.

**C-7 — Text fixes** (F-8, plus the F-3/F-7 comments). Folded into whichever of C-1..C-3 touches the file.

**C-8 — WiFi at boot** (F-5). Only if C-6 shows the blob holds a lock in NULL mode: stop WiFi after driver init on
repeaters and start it with the OTA session.

**C-9 — Companion light-sleep spike** (§5). XIAO, BLE only, measured. Separate decision; not needed for C-1..C-6.

**C-10 — nRF measurements, no code:** the Phase 1 PPK2 before/after on Wio/T1000-E, and the nRF54L console-UARTE
draw on the bench XIAO nRF54L15. Skip Phase 2 (QSPI DPD) and STM32WL stop2 for now.

**C-11 — Memory upkeep:** `pm-enablement-research` (RAK4631 covered, CPU PD default, BT locks exist),
`esp32-ext1-dio1-rtc-mux` (F-1 supersedes part of it).

## 8. Verification plan (Pass B, bench XIAO ESP32-S3 + T1000-E + nRF54L15 + Wio)

The XIAO is currently the slice-8 WiFi companion. It becomes a repeater (wipes the volume: export the key 0x17
first, re-import, re-apply bench channel 869.413 / 2 dBm).

0. Builds: XIAO repeater `CONFIG_PM=n` (A), XIAO repeater with C-2/C-3/C-6 debug (B) and release (C); the 5 Heltec
   repeaters and G2 build-only, memory diff against `wu3e76`; `role_builds` + `cfg_harness --diff`.
1. Boot, (B), USJ console inside the window: no `not wakeup capable`, no `polarity conflicts`; `get pm` counts
   sleeps. **First answer F-5** (sleep % with WiFi OTA compiled in); if it is 0, C-8 before anything else.
2. After the window: the USB device drops (expected, F-4). From here, over the air only:
   `remote_admin_test.py <T1000-E> <XIAO>`, all replies match.
3. RX PDR: XIAO (sleeping) and the nRF54L15 repeater (never sleeps) both on the bench channel. The T1000-E sends N
   packets on a private channel (never Public). Compare the two repeaters' recv counters. Runs: rxduty 0 and 1, and
   (A) vs (C). Pass = XIAO within noise of the nRF54 and of its own (A) run.
4. TX: over the whole run `sent == flood + direct`, and relays observed at the T1000-E.
5. Wake-cause sanity from `get pm`: GPIO wakes ≈ packets heard; timer wakes ≈ kernel deadlines.
6. Button: press → UI event + console window re-opens (C-5a).
7. Optional A/B proving F-3 on a non-RTC pad: build without the RXEN hold; PDR should fall.
8. Soak ≥ 12 h: no lost wakes, no stuck TX, counters sane.
9. Current: the architect's meter, (A) vs (C), idle on the bench channel.
10. Host tests unaffected (quick profile); Kconfig sweep for new symbols.

Hardware limit: none of this runs on a Heltec. The allowlisted boards would be re-declared by analogy (same code
path, RTC pads in digital function), which is why C-1(b) waits for a Heltec on the bench.

## 9a. Decisions (architect, 2026-09-26)

1. **C-1: neither.** Light sleep stays auto-enabled on the five boards: users need production builds to test with.
   F-1/F-2 are fixed by C-2 instead, in the same release.
2. **C-2: placement A**, the ZephCore helper.
3. **Button wake: yes**, a requirement.
4. **C-5: both**, and (b) is upstream's existing `powersaving` command, not a new `lightsleep` one. The pref already
   exists (`powersaving_enabled`, key `pwr_sav_en`) and ZephCore answered "Not implemented". Semantics chosen: *sleep
   unless turned off*. On light-sleep builds the default is on, and a one-time migration turns a stored 0 into 1
   (the field never meant anything on ZephCore, and every deployed prefs.json stores it). After that,
   `powersaving off` persists and blocks light sleep. Upstream replies are kept ("on - After 2 minutes" is ESP32's
   string; ours reflects the console window).
5. **C-6 `get pm`: yes**, on condition that the node sleeps exactly as much with it as without. Counters only,
   no extra wakes, no logging.
6. **C-9 companion spike: now.** The architect adds a question: is sleep still viable while a companion stays
   connected to the app all the time? Pass B answers it. Starting point: after sync ZephCore asks for a 15-45 ms
   interval with peripheral latency 4 (`ZephyrBLE.cpp:1014`), so an idle connected peripheral may skip up to 4
   events and needs a radio event only every ~75-225 ms. That is sleep-friendly *if* the S3 controller honours the
   latency and the esp_timer gap (F-6) is closed.
7. **nRF: skip QSPI DPD and STM32WL.** Measurements (C-10) remain optional.
8. **XIAO role switch: yes.** Test device; keys need not be kept.

## 9. Decisions needed

1. **C-1:** (a) button flag off, or (b) undeclare `light_sleep` on the five boards until validated? I recommend (b).
2. **C-2 placement:** A (ZephCore helper) or B (Zephyr patch 0019)? I recommend A.
3. **Button wake** stays a requirement (it costs nothing with C-2)?
4. **C-5:** (a) button re-opens the console, (b) `set lightsleep`: both, one, none?
5. **C-6 `get pm`:** OK to add a ZephCore-only CLI line?
6. **C-9 companion spike:** now, later, or never?
7. **nRF:** measurements only (C-10), skip QSPI DPD and STM32WL: agreed?
8. **XIAO role switch** to repeater for Pass B (it drops the slice-8 WiFi companion setup): OK?

## 10. Pass B log (2026-09-26)

### Implemented

| Candidate | Where |
|---|---|
| C-2 wake helper | `helpers/pm_esp32_wake.c` (new): radio IRQ (`dio1-gpios`/`irq-gpios`) + `sw0` as per-pin level wakes via IDF `gpio_wakeup_enable()`; CPU interrupt masked while in level mode; missed edge re-raised through `status_w1ts`; `powersaving` lock; `get pm` counters. `helpers/pm_sleep_guard.h` gained the API + stubs |
| C-2 EXT1 removal | patch 0003: DIO1 back to plain `GPIO_INPUT`, the d7cc4cb notifier deleted, preamble section rewritten ("DIO1 is a plain input"); regenerated with `core.abbrev=11` so only the real hunks move. `pm_esp32.overlay`: `&button0`, `&spi2`, `&lora0` overrides removed |
| C-3 holds | board files: V3/WT `board.overlay`, V4/V4.3/V4 R8/WTv2 DTS (NSS, RESET, VFEM_Ctrl GPIO7, Vext; V4 also CPS GPIO46), XIAO (NSS, RESET, RXEN), G2 (NSS, RESET). Wrong RTC_PERIPH comments rewritten to the isolation mechanism |
| C-5a | `pm_esp32_console.c`: `zc_pm_console_window_open()` (boot + every button edge), re-openable window |
| C-5b | `powersaving` (upstream strings) in `CommonCLI.cpp`; `powersaving_set` marker (`pwr_sav_set` in the "zc" JSON of both roles, `pwr_sav_en` added to the companion JSON); `powersaving_upgrade()` turns a stored 0 without the marker into the build default (1 on light-sleep builds) once, JSON and legacy loaders; applied at boot in `server_main_common.cpp` |
| C-6 | `get pm` (CommonCLI, first in `handleGetCmd`) |
| C-7 | `pm_esp32.conf` header, Kconfig help, console comment, CLI reference (`powersaving`, `get pm`) |

### Verification so far

- Host tests: 114/114. The first run failed UNIT-PJSON-004 ("an empty object changes nothing"): the migration
  rewrote a stored 1. Narrowed to "stored 0 without marker", which is exactly decision 4.
- XIAO repeater debug build with `pm_esp32.conf` by hand: boot log `light-sleep wake: radio GPIO39 (high)`,
  `btn GPIO21 (low)`, no EXT1 / "not wakeup capable" lines. First configure after regenerating 0003 re-ran
  CMake mid-build (patch resets touched files) and misclassified the role; a second pristine build was clean.
- **New finding F-10:** the XIAO's USB Serial/JTAG console accepts only the first host session after a reset;
  a second open gets pySerial write timeouts even inside the console window (so not sleep). Workaround on the
  bench: esptool into ROM (`--after no-reset`), `run`, one session. Not investigated further yet.
- Live-mesh RX comparison (architect's go-ahead: live channel, no flooding, no Public): XIAO repeater on
  869.618/62.5/SF7/CR5 at 2 dBm, `repeat off`; reference = T1000-E companion on the same channel (never
  sleeps). XIAO counters read over the air (upstream status request after login), T1000-E over USB.

### Findings during Pass B

- **F-5 confirmed, fixed.** With WiFi OTA compiled in (every S3 repeater), `get pm` showed **0 sleep entries**
  after the console window; the same build with `CONFIG_WIFI=n` entered light sleep. The driver starts WiFi at
  boot in NULL mode and the started library holds its modem lock. `pm_esp32_wake.c` now calls `esp_wifi_stop()`
  at boot on PM builds; `start ota` still works (AP up, `Started: http://192.168.100.1/update`, sleep blocked
  for the session, sleeping again after `stop ota`), and STA connect also calls `esp_wifi_start()` itself.
  So until this change **no S3 repeater ever light-slept in the field**, which is why F-1 never showed as deafness.
  (2026-10-09, §12: the lock is held while the WiFi radio is on, not while WiFi is started. An associated
  station in power save drops it between beacons.)
- **F-11 XIAO button/LED clash, fixed.** The upstream Zephyr board makes GPIO21 `led0` (onboard LED); ZephCore's
  heartbeat drove it, while our overlay also made it the user button (as upstream MeshCore does). The heartbeat
  pulled the "button" low: the first sleep ended with `btn1` and reopened the console window, forever. The XIAO
  overlay now deletes `led0` and gives the button a pull-up. An all-boards scan for pins claimed by two
  `*-gpios` properties found only this real clash (the GNSS `on-off-gpios`/`gps_enable` pairs are deliberate;
  Wio `spi3` shares a CS with `spi2` but is disabled).
- **F-12 Station G2 button polarity, fixed.** Our DT had it active-high; upstream reads it active-low
  (`MomentaryButton(PIN_USER_BTN, 1000, true)`). Now `GPIO_ACTIVE_LOW | GPIO_PULL_UP`. Untested on hardware.
  Button audit of every ESP32 board: all others already carry a pull-up, T-Beam's GPIO38 has an external one.
- **F-10 USJ reopen** (above) and, while sleeping, the USB device is unusable from the host: after enough
  detach/attach cycles Windows reported the port "not functioning", and after esptool reset attempts the XIAO
  stayed in the ROM bootloader, unreachable over USB and radio until a physical replug.
- The XIAO took an unprompted POR (USB supply drop) at ~13:47; host/hub side, not firmware.

### Live-mesh RX comparison (XIAO light sleep vs T1000-E, live channel, repeat off)

| Phase | Window | XIAO floods (+dups) | T1000-E floods | Ratio |
|---|---|---|---|---|
| A, `powersaving off` | 14:03-14:23 (20 min) | 38 | 40 (39 excl. my login) | 0.95 |
| B, sleeping | 14:57-15:28 (30.5 min) | 119 | 119 | 1.00 |

Phase B `get pm` at the end: `asleep 96.6% sleeps 535/8907 wake t139 g396 o0 radio396 btn0` (uptime includes
the 60 s test window). TX: `sent 4 = flood 2 + direct 2`. Radio wakes exceed packets because DIO1 also carries
preamble/header IRQs. Many idle entries are rejected by power.c as too short (8907 entries, 535 sleeps); the
helper's entry/exit cost is a few register writes. **Verdict: no packet missed while sleeping.**

### Companion light sleep (decision 6) and "constantly connected to the app" (decision 7 question)

Code in place, not yet on hardware (the XIAO wedged before the spike image could be flashed; needs a replug):
- `pm_policy_next_custom_ticks()` bounds every light sleep by the next esp_timer alarm, which is where the S3 BLE
  controller's modem-sleep wake timer (`btSlp`) lives. `CONFIG_PM_CUSTOM_TICKS_HOOK=y` in `pm_esp32.conf`.
- `main_companion.cpp` applies `powersaving` at boot. The spike build is the XIAO companion + `pm_esp32.conf` +
  `debug.conf` (debug skips the USB CDC transport); it has `ESP32_BT_CTRL_MODEM_SLEEP=y`, main-XTAL low-power
  clock, XTAL powered in light sleep. DRAM 80.5%.

Viability while connected, from the code: after sync ZephCore asks for a 15-45 ms interval with peripheral latency
4, so an idle link needs the radio only every ~75-225 ms. The controller releases its PM lock between events and
re-takes it from `btSlp`; with the esp_timer bound the SoC sleeps between events and wakes before the next one.
So yes in principle, and the saving is largest exactly in the idle connected state. What it costs: the main XTAL
stays on in sleep (~1 mA class instead of sub-mA), a wake per connection event, and the phone may not honour
the requested latency (then ~15-45 ms wakes). Open until measured: connection stability over hours (supervision
timeouts), event misses, reconnect after long idle. Blockers for production companions: a lock while USB CDC is
configured, locks around UI activity (display on, joystick), WiFi companions hold a lock by design.

Spike test plan (next): flash a local tree, pair over the dongle (its BLE address), then
(1) idle advertising 10 min and (2) held connection 30 min, `get pm` over BLE at the start and end of each,
T1000-E sends DMs to the XIAO companion on the live channel (never Public) to prove RX and delivery while asleep.

### Companion spike result (XIAO, BLE only, light sleep, 2026-09-26)

- Pairing works while awake; **pairing attempted while light-sleeping failed twice** (WinRT status 19 /
  cancelled). Bonded reconnects while sleeping work instantly.
- **Held connection, sleeping: works.** Run 1: 7.5 min connected after the window (ended by a physical replug).
  Run 2: 35 min held (25 min after the window), `get pm` + `stats-packets` every minute, 0 misses, replies
  0.1-0.4 s. After the window the SoC was asleep ~91 % of the time with the link up; ~5 sleeps/s, nearly all
  ended by the timer (the esp_timer bound: connection events every ~225 ms = 45 ms x latency 4 accepted by Windows).
- **LoRa RX while connected and sleeping: 130 floods vs T1000-E ~130** over the same 35 min (ratio ~1.0).
- Not measured: current (XTAL stays powered in sleep), hours-long stability, a phone (vs the Windows dongle),
  pairing under sleep (needs a lock during SMP, or pair within the console window).
- Productising needs, besides a measured current win: a lock while USB CDC is configured, locks around UI
  activity, a decision on pairing (block sleep while advertising in pairing mode / while an SMP exchange runs).

- Not declared: `light_sleep: true` for the XIAO (wait for the soak). G2: build-only, fixes untested.

## 11. nRF54L console UART and optional GPS (2026-09-26, after Pass B)

Architect: no meter available, so firmware and bench tests only, and a released receiver is assumed to draw less.
The XIAO nRF54L15 must keep the option of a user-fitted GPS.

Findings:
- An interrupt-driven or polled nRF UARTE with an RX pin gets STARTRX in `uarte_periph_enable()` and never
  stops. nRF52: every enabled hardware UART is a GNSS port (console is USB CDC), and Phase 1 suspends those.
  nRF54L (XIAO nRF54L15, ME25LS02, LR2021 EVK): the console `uart20` is armed 24/7; the XIAO also had `uart21`
  (header serial D6/D7) enabled and armed with nothing using it. Console RX pins are all on P1 (GPIOTE-capable).
- The GPS UART suspend was gated on GPS power control because of the RXTO hang (RAK3401, 1.16.6). Patch 0010
  bounds that wait (4 ms, then the peripheral is disabled and the events cleared) and resume re-arms cleanly.

Done:
- `xiao_nrf54l15/board.overlay`: optional `gnss-nmea-generic` on `uart21` at 9600 (RAK4631/V3 pattern). A user
  wires an NMEA module to D6/D7 and it works on the release image.
- `gps_power.cpp`: the power-control requirement dropped from `HAS_GPS_UART_PM`; comment rewritten. Newly
  suspending boards: gat562_30s, muziworks_r1neo, rak3401_1watt, rak4631, xiao_nrf54l15.

Verified:
- Streaming-into-suspend stress (temporary hook, never in the tree): T1000-E companion, GPS on, AG3335
  streaming NMEA at 115200, `pm_device_action_run(SUSPEND/RESUME)` 3 x 300 times at random points of the
  stream: 0 failures, no hang, slowest suspend 640 us (the 4 ms bounded fallback never needed), NMEA callbacks
  back at 1 Hz right after every round.
- XIAO nRF54L15 repeater with the new node: boots, GPS acquiring (nothing fitted), 10 x `gps off`/`gps on`
  (suspend after the sleep commands, resume before the wake byte) clean, two reboots clean.
- Bench note: the first openocd flash of that image crash-looped in LittleFS through a 0xFFFFFFFF function
  pointer (part of the image not in RRAM); a reflash with `verify_image` fixed it and it has booted cleanly
  since. Always add `-c "verify_image <hex>"` to the manual openocd line.

Open (architect): idle-console candidate (suspend `uart20` after a 10 min window, P1 GPIO wake on the RX
start bit, first keystroke after idle lost) for the three nRF54L boards.

## 12. WiFi station: modem sleep and light sleep (2026-10-09)

Out of GH #107: a Heltec V4.3 repeater ran about 20 C cooler than stock, and back at 45 C once the MQTT uplink
connected. Until this section a station disabled WiFi power save and held a permanent sleep block (§2 item 7,
§10 F-5). Research and bench runs on the XIAO ESP32-S3, Zephyr pin `74b7173e9c9`, hal_espressif `b16851b3c2`.

### What the lock really is

`wifi_apb80m_request()` / `_release()` is a counted `esp_pm` lock (`esp_wifi/src/wifi_init.c`) mapped to
`pm_policy_state_all_lock_get/put` (`zephyr/common/pm_locks_zephyr.c`, `pm_impl_zephyr.c`). Disassembly of
`libnet80211.a` and `libpp.a` shows the callers: `wifi_rf_phy_enable()` takes it when the first user turns the
WiFi radio on, `wifi_rf_phy_disable()` returns it when the last user turns it off (OSI slots 200 and 204); those
are reached from `pm_dream` / `pm_sleep`, the connected power-save state machine, and inline from
`wifi_hw_start` / `wifi_hw_stop`. The lock means "the WiFi radio is on", not "WiFi is started":

- NULL mode (F-5) and a started but unassociated station never turn the radio off. Disconnected power management
  (`sta_disconnected_pm`) is compiled off in the Zephyr port, so an uplink node whose access point is away stays
  awake.
- An associated station in power save drops the lock between the beacons it listens to.

### What wakes the SoC

The MAC's TSF timer is a light-sleep wake source of its own on the S3 (`RTC_WIFI_TRIG_EN`,
`ESP_SLEEP_WAKEUP_WIFI`). `esp_wifi_init()` arms it in every `CONFIG_PM` build and `esp_light_sleep_start()`
passes the library its wake-ahead time on every sleep (`sleep_modes.c`, `periph_inform_out_light_sleep_overhead`).
The kernel timeout and esp_timer play no part in the beacon wake; the library's software timers do run on
esp_timer, which the custom-ticks hook already bounds (F-6).

### The gap against ESP-IDF, closed in ZephCore

IDF asks `esp_wifi_internal_is_tsf_active()` before every light sleep and skips the sleep on yes
(`esp_pm_register_skip_light_sleep_callback`). Zephyr put that check into the WiFi driver's device-suspend hook,
which runs only with `CONFIG_PM_DEVICE_SYSTEM_MANAGED`; ZephCore pins that off. Measured without the check: 46 %
of sleep entries (two per beacon) found the TSF active and returned at once with no wake cause. Nothing broke in
8 minutes, but they are wasted entries into a state IDF never enters. `pm_policy_next_custom_ticks()` now returns
0 while the TSF is active. The check applies only once a station has been started: with WiFi stopped (every plain
repeater) the MAC is powered down and its register is not read.

### Bench (scratch image with a timed schedule, reporting over MQTT; 80 MHz; guest AP, DTIM 1)

| Mode | Asleep | WiFi wakes/s | Die temperature |
|---|---|---|---|
| Power save off, sleep blocked (before) | 0 % | - | 47.3 C |
| Min modem sleep, sleep blocked | 0 % | - | 34.5 C |
| Min modem sleep, light sleep | 90.2 % | 9.3 | 27.2 C |
| ... with the TSF check | 88.6 % | 9.4 | 27.8 C |
| ... and a 1 s MQTT poll instead of 100 ms | 89.8 % | 9.6 | 27.0 C |
| Max modem sleep (every third beacon) | 95.2 % | 3.2 | 25.6 C |

One MQTT session for the whole 43 minutes, no WiFi disconnect, no late report (worst arrival jitter 0.36 s). Two
15-minute TLS runs gave the same temperatures; the TLS connect took 843 ms at 80 MHz and 465 ms at 240 MHz, and
240 MHz ran about 3 C warmer in both awake modes and the same in light sleep. LoRa packets were received and
published in every sleeping phase (live channel, `repeat off`); delivery ratio against a reference node was not
measured. Ambient was not measured and there was no current meter.

### The 2026-04-07 "power save resets MQTT" comment

It did not reproduce. `poll_socket()` returns `-ECONNRESET` for any `POLLHUP` or `POLLERR`, so the log line the
comment rested on never showed a TCP reset: a broker closing, a keepalive timeout, a TLS error and a local TCP
timeout all print it. The comment came two days after the observer role was written, on the old Zephyr pin; the
WiFi driver has since gained an event task, TX retry and real send error codes. Min modem is also ESP-IDF's
default.

A second cause of that log line, found the same day with the real image on an idle link (bench channel, nothing
to publish): the session ended exactly 120 s after the node's last publish, every time. The broker
was test.mosquitto.org on its TLS port, which closes a connection that has been silent for exactly 60 s. Zephyr's
`mqtt_live()` sends PINGREQ only once the full keepalive (60 s) has elapsed, so the ping and the broker's cut-off
race; the first ping usually wins, the second loses. A PC client pinging every 60.08 s is cut the same way, one
pinging every 45 s is not, and the broker's plaintext port tolerates the late ping. Nothing to do with power
save, and present before this change. The scratch runs above never saw it because they published every 10 s.
Fixed the same day (architect's go-ahead): the poll loop sends PINGREQ itself once a quarter of the keepalive
is left (`mqtt_keepalive_time_left()` + `mqtt_ping()`, 45 s into a 60 s keepalive) and no longer calls
`mqtt_live()`.

### Implemented

| What | Where |
|---|---|
| Power save is a parameter of the station. Observer and uplink keep the driver default (min modem); the WiFi companion still requests it off | `adapters/wifi/ZephyrWiFiStation.{h,c}`, the three callers |
| The sleep block follows the link and the client's session: held until the link is ready and the client has reported a session, taken again when either is lost | `ZephyrWiFiStation.c` (`zc_wifi_station_session_up()`), `adapters/mqtt/ZephyrMQTTPublisher.c` (up at CONNACK, down when the session ends) |
| TSF check, applied once a station has been started; WiFi wakes counted on their own in `get pm` (`w`, taken out of `o`) | `helpers/pm_esp32_wake.c`, `helpers/pm_sleep_guard.h` (`zc_pm_wifi_station_started()`) |
| Keepalive ping a quarter of the keepalive early (see the comment section above) | `adapters/mqtt/ZephyrMQTTPublisher.c` poll loop |
| Observers run at 80 MHz like every other role (architect, 2026-10-09; 240 MHz before). 80 MHz is the lowest clock WiFi runs at; the cost is the TLS connect time above | `CMakeLists.txt` ESP32 CPU clock block, `boards/common/esp32_cpu_80mhz.overlay` |

Not done, on purpose: max modem sleep (5 points of sleep for lost broadcast frames; it would need gratuitous
ARP), a slower MQTT poll (no measurable gain), `MAC_BB_PD` and the IRAM options (gain not measurable without a
meter), system-managed device PM.

The driver's `NET_REQUEST_WIFI_PS` can only select "off" or max modem; min modem is what the driver sets at
init (`ESP32_WIFI_STA_POWER_SAVE_MIN_MODEM`, the Kconfig default), which is why the station requests nothing for
it.

### Verification of the implementation (2026-10-09)

- Host tests 114/114.
- Builds, each against a baseline of the tree before the change (a local tree and `new2`): XIAO ESP32-S3
  repeater + uplink + `pm_esp32.conf`, Heltec V4.3 repeater + uplink, Heltec V4.3 repeater, Heltec V3 observer
  (now 80 MHz), XIAO ESP32-S3 WiFi companion. No new Kconfig or compiler warnings. Code grows by 48 to 272 bytes
  of flash and 8 to 40 bytes of DRAM (Heltec V3 observer 314,640 to 314,680 B, 78.85 %).
- The bench table above comes from the scratch experiment image, which set min modem explicitly at link-up; the
  implementation relies on the driver default. The two checks below ran the implementation itself on the XIAO:
  bench channel, 2 dBm, `repeat off`, guest AP, test.mosquitto.org on its TLS port (the strict one), link idle.
- Real image: one session for 15 min 36 s, ended by the bench, not by the broker; 10.5 minutes of that after
  `powersaving on`; the three 300 s status heartbeats on time. Before the keepalive change the same setup dropped
  the session every 120 s.
- Real tree plus one bench-only report over MQTT every 100 s (`get pm`, `esp_wifi_get_ps()`, die temperature),
  because a sleeping node's console cannot be read (below): power-save mode 1 (min modem) without any request
  from the station; over 700 s after the console window closed 91.2 % asleep, 18.8 sleeps/s out of 21.9
  entries/s, 9.55 WiFi wakes/s, 9.1 timer wakes/s, 0.06 "other" per second; die 37.5 C two minutes after boot
  (awake, modem sleep, still falling) and 25.6 C asleep; one session for the whole 15 minutes.
- The same instrumented image left running afterwards: 58.6 minutes of uptime, 86.2 % asleep overall (the
  console window included), still on its first session, die 25.6 C.
- Not verified on hardware: a plain repeater without the uplink on this code (the TSF check is skipped unless a
  station was started; the real image did go USB-dead after its console window as a plain repeater, which is
  what sleeping looks like, but no counters were read), a Heltec board, the observer at 80 MHz, the WiFi
  companion image.

Bench traps found on the way (XIAO ESP32-S3, USB Serial/JTAG console):

- Opening the port while the board is still booting leaves the console deaf for that boot (the F-10 pattern).
  Wait for the node's MQTT "online", then open one session.
- After a node has light-slept, its console takes no input even while it is awake again, and `esptool` cannot
  reset it; a replug followed by `esptool` inside the console window works without touching the console.
- A sleeping uplink node can be made to end its session from anywhere: connect to its broker with its client id
  (the node name). It then stays awake for the 5 s reconnect back-off. That was not long enough to get the USB
  console back, but it is a way to prod a node.

### Companion (spike only, nothing implemented)

A XIAO WiFi companion with `pm_esp32.conf` by hand, the block released at link-up: 76 to 79 % asleep with WiFi
associated and BLE advertising; inbound TCP 25 of 25 (connect 20 to 138 ms, reply 74 to 101 ms, as when awake);
bonded BLE reconnects 3 of 3 and a held connection 15 of 15. Then, under three minutes after one USB CLI
session, the node re-sent one reply without end and handled no more commands: the multi-transport stall
(the maintainer's notes, 2026-10-06) with light sleep as the trigger, because sleep breaks the USB link without a
DTR drop. Cause inferred from the symptom. So the radios are no longer what stops a sleeping companion (§5); a
USB session is. The station keeps its block for the companion.

### Open

- A soak of hours; a Heltec V4.3 (none on the bench); an access point with DTIM above 1; access point and broker
  loss while sleeping; LoRa delivery ratio against a non-sleeping reference; current.
- An uplink node whose access point is away stays awake (the library's lock, above). Stopping WiFi between
  connection attempts would fix it; not done.

### GH #107 follow-up (2026-10-15)

Field report, Heltec V4.3 repeater with the MQTT uplink, 1.17.7 (which has everything above): about 35 % asleep,
with stretches of minutes awake, also with the uplink off. With four local changes, 89.0 % after 1.5 h
(`sleeps 41020/71542 wake t21072 g744 w19135 o69`). What each change does, from the code:

1. **GPS UART disabled in the overlay.** The board's optional GNSS node with nothing fitted held the sleep lock
   for the 5-minute server window at boot and after every telemetry request. That was the stretches awake. Fixed
   in firmware by the boot probe (LLD 10 §21).
2. **`CONFIG_ESP32_WIFI_STA_POWER_SAVE_MAX_MODEM=y`.** The choice only selects what `esp32_wifi_dev_init()` passes
   to `esp_wifi_set_ps()` at init (`zephyr/drivers/wifi/esp32/src/esp_wifi_drv.c`); the listen interval is
   `wifi_sta_config_t.listen_interval`, which the driver's connect leaves 0, so the library's default of 3 beacons.
   It is the same mode `NET_REQUEST_WIFI_PS` selects at runtime when enabled, there with an explicit interval. Our
   bench (table above): 95.2 % against 90.2 % asleep, 3.2 against 9.3 WiFi wakes/s, 25.6 against 27.2 C. The
   reporter's 89 % with max modem matches our min-modem figure, so their gain came from item 1. Cost: with DTIM 1
   the station hears one beacon in three and misses the broadcast and multicast buffered behind the other two
   (the router's ARP requests among them), and inbound unicast waits up to about 300 ms at the access point. An
   MQTT client talking every 45 s or less keeps the router's ARP entry fresh, and Linux routers re-probe a stale
   entry by unicast first, which is why it held for the reporter; when it does not hold, the inbound path fails
   with nothing on the node to see it. Unchanged: not the default (§12 "Not done"). The WiFi companion is not
   affected either way: it requests power save off at link-up.
3. **`CONFIG_ESP32_WIFI_SLP_DEFAULT_MIN_ACTIVE_TIME=10`** (default 50, IDF's; range 8 to 60).
   `hal_espressif` `esp_wifi/src/wifi_init.c` hands it to `esp_wifi_set_sleep_min_active_time()` at init. It
   applies in both modem-sleep modes: once the station is active (it sent, or received unicast) it stays awake at
   least this long, refreshed by every packet. Broadcast after a DTIM beacon is governed by
   `SLP_DEFAULT_WAIT_BROADCAST_DATA_TIME` (15 ms), not by this. An uplink node becomes active for its own traffic
   only (publishes, PINGREQ every 45 s), so the most it saves is 40 ms per exchange, well under 1 % of the time at
   one publish every few seconds. [infer] Below the broker's round trip (tens of ms over the internet) the station
   dozes between its packet and the reply (TCP ACK, PINGRESP), and the reply then waits at the access point for the
   next beacon's TIM and a wake to fetch it: more wakes and latency per exchange, not fewer. Not taken.
4. **MQTT poll 100 ms to 3000 ms.** Measured in §12 at 1 s: no difference (89.8 against 88.6 %). The poll timeout
   is also the publish latency (the queue drains between polls), so 3 s delays every packet report by up to 3 s.
   A wake on enqueue (an eventfd in the poll set) would allow a long timeout at no latency cost; not done, as there
   is no measured gain to buy.

## 13. Companion light sleep (2026-10-09)

Architect's decisions, same day as §12: companions may light-sleep, **opt-in** (`powersaving on`; the default on
a companion stays off), on **every board that can**, WiFi companions included; getting USB back on a sleeping
node by the user button or by `powersaving off` from the app's CLI is acceptable.

### Which boards

A second manifest capability, `light_sleep_companion: true`, beside `light_sleep` (which stays the repeater's).
It adds `pm_esp32.conf` to the companion build. Declared on the five boards that declare `light_sleep` (Heltec
V3, V4, V4.3, Wireless Tracker and Wireless Tracker V2) and, by the architect's decision the same evening, on
the XIAO ESP32-S3 and the Station G2, which do not: "it's opt-in anyway, at least users will test it". The two
capabilities are therefore independent. A repeater sleeps by default, so `light_sleep` waits for validation on
hardware; a companion sleeps only when asked. The XIAO is the board all of §12 and §13 was measured on. The
Station G2 has its wake pins and pin holds in place (§4, §10) and has never run with light sleep.

Why a separate capability: light sleep costs about 4 KB of DRAM, and a WiFi + BLE companion without PSRAM does
not have it to spare. With `pm_esp32.conf` and nothing else the Heltec V3 companion overflowed `dram0_0_seg` by
1,424 B and the Wireless Tracker by 1,080 B (V3 still by 1,216 B with CPU power-down in light sleep off); they
had 2,480 B and 2,616 B free without it. The architect chose contacts over the offline queue (2026-10-09):
Heltec V3 140 to 120 contacts (2,336 B spare), Wireless Tracker 130 to 110 (2,680 B spare), 188 B per contact,
the queue stays at 256. Where the V3 companion's 378 KB goes: 74 KB code in RAM, 74 KB library heap, 80 KB
companion object (offline queue 44 KB, contacts 26 KB), 40 KB stacks, 27 KB BLE buffers, 19 KB TCP/IP, 14 KB
WiFi state, 13.5 KB radio and packet pool. Upstream is not this tight because it builds one transport per
image; ZephCore runs BLE, WiFi and TCP together (ADR 0009).
The XIAO ESP32-S3 and Station G2 repeaters took `pm_esp32.conf` by hand only until 2026-10-10; both declare
`light_sleep` since then (§15).

### What holds a sleep block on a companion

| Holder | Rule | Where |
|---|---|---|
| `powersaving` off (the default) | permanent block | `main_companion.cpp`, `NodePrefs.h` (`POWERSAVING_DEFAULT` 0 for the companion role) |
| USB host on the bus | from reset, configuration or resume until suspend or VBUS loss | `adapters/usb/ZephyrUSBCDC.cpp` (`host_present()`) |
| Serial session on a plain UART | from its first frame until reboot | `adapters/usb/ZephyrCompanionUSB.cpp` |
| BLE link not yet encrypted | from `connected` until security level 2, or disconnect | `adapters/ble/ZephyrBLE.cpp` (`unencrypted_hold_set()`) |
| Display on | from on until off (auto-off 10 s by default) | `helpers/ui/display.c` (`disp_set_on()`) |
| WiFi link not ready | as §12, with no client session to wait for; WiFi power save on in light-sleep builds | `app/CompanionWifi.cpp` |
| Console window, LoRa transmit, GPS acquiring | unchanged (§2) | |

Why each:

- **USB.** Light sleep stops the USB clock and the host loses the device without a DTR drop. On the bench that
  is exactly the trigger of the multi-transport stall (§12, companion spike). So no sleep while a host is there.
  The price: a sleeping node cannot enumerate when it is plugged in, and these boards cannot sense the cable.
  The user button opens the console window (awake for `ZEPHCORE_PM_BOOT_AWAKE_MS`), the host then enumerates and
  the block takes over; `powersaving off` over BLE or TCP does the same for good.
- **BLE.** Advertising, bonded reconnects and a held encrypted connection survive light sleep (the controller
  drops its lock between events and its wake timer bounds the sleep, F-6). A fresh pairing did not (September
  spike, twice). The block covers connect, pairing and the first encryption.
- **Display.** Someone is using the UI. It also keeps the display block out of the question of what an I2C or
  SPI transfer to the panel does when the SoC sleeps in the middle of it. This applies to repeaters with a
  display as well: they stay awake until the display's auto-off.
- **WiFi.** As §12. A companion has no MQTT session, so `CompanionWifi` reports "session up" at start and the
  station's block follows the link alone.

### What a declared board gets even with `powersaving` off

`CONFIG_PM` itself: the BLE controller's modem sleep (`ESP32_BT_CTRL_MODEM_SLEEP`, default with PM), WiFi stopped
at boot until the station connects (F-5), WiFi power save on for the WiFi companion, the console window and the
pin holds. None of them makes the SoC sleep.

### Known limits

- The user button opens the 10-minute console window on every press, on a companion too. Fine for getting USB
  back; long for someone who only wanted to look at the display.
- PWM (LED brightness, buzzer) stops while the SoC sleeps. No declared board has a buzzer; a PWM heartbeat LED
  blinks shorter.
- A companion on a plain UART (Heltec V3 through its USB bridge): a serial session has no DTR and never ends,
  and UART RX cannot wake the SoC. `ZephyrCompanionUSB` blocks sleep from the first frame of a serial session
  until reboot. A sleeping node does not hear the first frame; on the V3 opening the port resets the board
  through the bridge, which starts the console window.
- The joystick UI's directions are not wake pins (only the radio IRQ and `sw0` are). No declared board has one.

### Verification (2026-10-09, XIAO ESP32-S3 powered from the PC, PC Bluetooth dongle, guest AP, bench channel)

Builds: companions of all five declared boards, the XIAO with `pm_esp32.conf` by hand, the XIAO and LoRa-E5
(plain UART) companions without it, the Wio Tracker L1 companion and a Heltec V4.3 repeater; warnings identical
to the baselines that exist (Heltec V3 and XIAO companions). Host tests 114/114. Manifests: 47, 0 errors.

Real image (`powersaving` default off confirmed on a fresh node):

- `powersaving on` from the BLE CLI with the PC attached: 0 sleep entries in 2.5 minutes, so the USB host block
  holds; USB, BLE and TCP all answered throughout and afterwards.

Bench-only copy with the USB host block removed and nothing else changed (a PC-powered board cannot otherwise
sleep); USB was not touched while it ran:

| Situation | Asleep | Sleeps/s | of which WiFi |
|---|---|---|---|
| BLE advertising, WiFi associated | 76 to 78.5 % | 29 to 31 | 8.3 to 8.6 |
| BLE connection held, WiFi associated | 72.5 % | 42 | 7.7 |

- TCP from the PC, a fresh connection every 15 s for 17 minutes: 70 of 70 (63 of them asleep), connect 11 to
  330 ms (median 81), reply 73 to 202 ms (median 101).
- BLE while asleep: bonded reconnect with a CLI exchange 3 of 3 (1.1 to 3.7 s); a held connection polled every
  9.5 s for 4 minutes, 24 of 24, replies 79 to 179 ms; fresh pairing 5 of 7, each success about 8 s.
- The two pairing failures returned WinRT status 19 in 0.7 s, too fast for a pairing exchange. The same failure
  showed on the awake node (3 of 5 there), so it belongs to the PC side, not to sleep. That also puts the two
  failures of the September spike in doubt: they may never have been sleep's doing. The block from connect to
  encryption stays; it is cheap and it is what was tested.
- `powersaving off` over TCP ended it; the 1200-baud touch then worked at once, after 17 minutes of sleeping
  with the PC attached. No stall.

Not verified on hardware: any of the five declared boards (none on the bench), so the display block, the UART
session block and the trimmed contact counts are build-verified only; a phone; hours; current.

## 14. Resume order after the 2026-10-10 Zephyr bump

Zephyr `3ffa4f7a4ff` put `pm_system_resume()` back to its legacy order. With `PM_DEVICE_SYSTEM_MANAGED=n`, as
we build it:

| Zephyr pin | Order on wake |
|---|---|
| before 2026-09-14 (`a6d30fc0a3b`), and from `11808e9ea8a` (2026-10-10) | `pm_state_exit_post_ops()`, exit notifiers, `sys_clock_idle_exit()` |
| `3e7672a71bd` (2026-09-26) to `74b7173e9c9` (2026-10-06) | `pm_state_exit_post_ops()`, `sys_clock_idle_exit()`, exit notifiers |

Sections 2 to 13 were written and benched on the second row. The first is what ships from the 2026-10-10 pin;
the second is still selectable as `CONFIG_PM_EARLY_SYSTEM_TIMER_RESUME` (experimental, default off). The
disassembly of `pm_system_resume` in a light-sleep image shows which one a build has.

What it changes. `post_ops` turns interrupts on (section 2 step 5), and `wake_state_exit()` re-raises the
interrupt of every wake pin that is still active (section 7, C-2). That interrupt is served at once, inside the
notifier, which is now before the kernel clock is made up for the sleep: the OS-tick systimer counter stands
still in light sleep, and `sys_clock_idle_exit()` (`esp32_sys_timer.c`) adds the missed cycles and announces the
missed ticks afterwards. A relative timeout started in that interval is counted from the tick the SoC fell
asleep at, and the announce then takes the sleep's length off it.

| Re-raised interrupt | What its handler does | Effect |
|---|---|---|
| Radio (DIO1 / IRQ line) | `k_work_submit_to_queue()` to the driver's queue; no timeout, no time read | None. The scheduler stays locked until `pm_system_resume()` returns, so the work item runs on the corrected clock |
| User button | `button_pressed()` -> `zc_pm_console_window_open()` -> `k_work_reschedule(K_MSEC(ZEPHCORE_PM_BOOT_AWAKE_MS))`; also the `gpio-keys` debounce | The console window opened by a press that woke the node is short by the length of that sleep. Mean sleep on the bench repeater: about 3.3 s, against a 600 s window. The debounce comes due at once and reads the pressed pin |

`wake_state_exit()` itself reads `esp_timer` and GPIO registers and is not affected. Interrupts that were pending
at wake are served inside `post_ops` in both orders.

**Rule:** nothing an exit notifier triggers may start a timeout or read kernel time. The button handler breaks
it today; the cost is seconds. Open (architect): move the window's `k_work_reschedule()` out of the interrupt
handler into a plain work item, which is right under either order, or select
`CONFIG_PM_EARLY_SYSTEM_TIMER_RESUME` in `pm_esp32.conf`.

Verification on the new order (2026-10-10, XIAO ESP32-S3 repeater with `pm_esp32.conf`, T1000-E as the peer,
869.500 MHz): 20 of 20 zero-hop adverts received while asleep, over-the-air login on the first attempt four
times, `get pm` -> `on asleep 46.8% sleeps 157/2557 wake t51 g106 w0 o0 radio106 btn0` after 19.5 min of uptime
(10 min of it the console window), no reset, `powersaving off` over the air brought the USB console back. The
sleep share is `esp_timer` time over kernel uptime, so it also shows the kernel clock is made up: uncorrected,
it would read near 90 %. The button path was not exercised (nothing on the bench presses it). Record:
`westchanges/11808e9ea8a_2026-10-10.md`.

**2026-10-22: resolved upstream.** Zephyr `6ff552bc237` ("fix kernel uptime loss on light sleep wakeup") removes the
interrupt enable from Espressif's `pm_state_exit_post_ops()` (Xtensa now only writes INTENABLE back; RISC-V no
longer calls `rv_utils_intr_global_enable()` / `irq_unlock(0)`) and drops `select PM_STATE_SET_IRQ_UNLOCKED`, so
`pm.c` takes its IRQ-locked path and the idle thread's `arch_irq_unlock()` after `pm_system_resume()` is the
first point any interrupt runs. Whatever `wake_state_exit()` re-raises, and anything pending at wake, is now
served after `sys_clock_idle_exit()`. The console window opened by a press that woke the node is no longer short
by the sleep length, and the rule above holds by construction; neither open option (moving the
`k_work_reschedule()` into a work item, `CONFIG_PM_EARLY_SYSTEM_TIMER_RESUME`) is needed. `wake_state_exit()` now
runs with interrupts masked; it reads `esp_timer`, the wake causes and GPIO registers only, which is fine there.
Checked in the `xiao_esp32s3` repeater image: `pm_state_exit_post_ops` lost its `rsil a2, 0`, and
`PM_STATE_SET_IRQ_UNLOCKED` is gone from all 38 ESP32 configs. Not benched on hardware yet.

Same pin, `c33a47866a6` / `937b32ccbf2`: `esp32_lptim_hook_on_lpm_entry()` bounds the light-sleep length by the
next `esp_timer` alarm (`esp_timer_get_next_alarm_for_wake_up()`), and skips sleep with `k_cpu_idle()` when that
alarm is already due. BT controller and Wi-Fi alarms are now served on time instead of after the kernel deadline;
expect more `wake t..` and possibly a lower `asleep` share in `get pm` on BLE/Wi-Fi builds (bench item, compare
with the 2026-10-10 figures above). Record: `westchanges/b70dbaf045e_2026-10-22.md`.

## 15. XIAO ESP32-S3 and Station G2 repeaters declared (2026-10-10)

`light_sleep: true` added to `boards/esp32/xiao_esp32s3/zephcore.yml` and `boards/esp32/station_g2/zephcore.yml`
by the architect's decision: their repeater builds now take `pm_esp32.conf` automatically and sleep by default
(`powersaving` defaults to on, and prefs from firmware that stored the field without acting on it are read as on
once, so an updated node starts sleeping). Seven boards declare `light_sleep`, the same seven that declare
`light_sleep_companion`. No code changed: wake pins and pin holds were already in place for both (§4, §10 C-3).

What the declaration rests on:

- **XIAO ESP32-S3**: the board every repeater measurement in §10, §12 and §14 was taken on, always with
  `pm_esp32.conf` passed by hand: no packet missed while sleeping against a T1000-E (§10), sleep with the uplink
  connected (§12), 20 of 20 adverts and four over-the-air logins on the current Zephyr pin (§14). The >= 12 h soak
  of §8 step 8 has no recorded result; the declaration does not wait for it.
- **Station G2**: wiring only. DIO1 GPIO48 and the button GPIO38 as wake pins, NSS and RESET held, no MCU-driven
  FEM pin (§4); the button polarity fix F-12 is untested. It has never run with light sleep, as a repeater or as
  a companion: the release notes ask for reports. This is the one board that carries `light_sleep` without the
  hardware validation the manifest schema asks for.

What users of both boards get with it: F-4 and F-10. Both console over the S3's USB Serial/JTAG, so outside the
console window (10 min after boot and after each button press) the USB device detaches and reattaches on every
sleep; `powersaving off` over LoRa keeps it attached.

Also corrected: the by-hand example in `pm_esp32.conf` named the XIAO (and had lost its line break); it now
names the Heltec V4 R8, which qualifies by wiring and is still undeclared.

## 16. UART pads in light sleep after the 2026-11-15 Zephyr bump

From the 2026-08-07 pin (`35987fa585b`) until the 2026-11-12 pin, `uart_esp32_pm_action()` held every UART pad
(`esp32_sleep_gpio_hold_config()`) at light-sleep entry. Without it, sleep isolates the pins: a floating RX line
reads as a break, which stores a null byte and leaves an interrupt pending. The hold froze TX as well, dropping
bytes still in the shifter.

From the 2026-11-15 pin (`fb6b86bd9f8`, `865de4ec88c`) the hold is gone. With `CONFIG_PM` a `POST_KERNEL`
`SYS_INIT`, ordered after the GPIO driver's init (which turns sleep-select on), clears sleep-select on every pin of
every enabled UART's default pinctrl state, so the pads keep their active configuration through the sleep. It is
the mechanism `pm_esp32_wake.c` uses for the wake pins (`gpio_ll_sleep_sel_dis()`), on different pins; the pins
we hold with `ESP32_GPIO_SLEEP_HOLD_EN` (SX1262 NSS/RESET, FEM enable) are untouched.

Boards affected: the `pm_esp32.conf` builds (light-sleep repeaters, and companions after `powersaving on`) with a
GNSS UART (Heltec V3, V4, V4.3 with the optional module, Wireless Tracker, Station G2), and the console UART0 on
every one of them. UART RX still cannot wake the SoC (section 13, known limits). Not benched: a Wireless Tracker
repeater with GPS on should keep its fix through an hour of sleep cycles.
Record: `westchanges/7cd4b562b30_2026-11-15.md`.

## 17. Wall-clock accuracy in light sleep (2026-11-24)

The time a node spends in light sleep is counted by the RTC slow clock, which on every declared board is the
internal ~136 kHz RC oscillator (`CLOCK_CONTROL_ESP32_RTC_CLK_SRC_INT_RC=y`; no board selects a 32 kHz crystal).
Deadlines stay correct, but the wall clock (`ZephyrRTCClock`, epoch offset plus `k_uptime_get()`) runs fast by
hundreds of ppm while the node sleeps.

### Mechanism

`esp_light_sleep_start()` (`modules/hal/espressif/components/esp_hw_support/sleep_modes.c`):

- before each sleep, re-measures the RC period against the 40 MHz crystal over only 10 slow-clock cycles
  (`RTC_CLK_SRC_CAL_CYCLES`, about 73 us). Zephyr does not define `CONFIG_PM_ENABLE`, so this runs on every sleep;
- reads the RTC counter, then `esp_timer`;
- on wake, sets `esp_timer` to its value at sleep start plus the RTC ticks converted with that period.

`sys_clock_idle_exit()` (`zephyr/drivers/timer/xtensa_sys_timer.c`) takes the span from `esp_timer` and folds it
into CCOUNT exactly; it adds no error of its own. The wall clock is only as good as the RC oscillator over the
sleep.

### Measurements (XIAO ESP32-S3 companion, `powersaving on`, PC reference disciplined to a LAN stratum-1 server)

| Condition | Sleeps/s | Asleep | Mean sleep | Clock rate | Per day |
|---|---|---|---|---|---|
| Awake (USB host present), 9 h | - | 0 % | - | +24.2 ppm (the 40 MHz crystal) | +2.1 s |
| BLE link held, 2.4 h | 22.7 | 77 % | 34 ms | +166.6 +- 1.0 ppm | +14.4 s |
| BLE link dropped, 3 x 30 min | 7.4 | 88 % | 119 ms | +486 / +490 / +499 ppm | +42 s |

The gain per second asleep grows with the length of a sleep (about 186 ppm at 34 ms, 530 ppm at 119 ms), so it is
neither a fixed amount per sleep nor a constant calibration error; both were ruled out by the dropped-link run.
A fit of +665 ppm while asleep minus about 16 us per sleep matches both runs, but two points cannot confirm a
two-parameter model. The likely cause is that the RC oscillator runs faster asleep (lower supply) than in the
awake moment it is calibrated; not proven. Data and tools: a local tree (`run3`, `run5_xiao_ble`,
`run6_drop`, `drift_log.py`, `phase_test.py`).

### The 40 MHz crystal is no way out

BLE builds keep the main crystal powered in light sleep (`CONFIG_ESP32_BT_CTRL_MAIN_XTAL_PU_DURING_LIGHT_SLEEP=y`,
`LPCLK_SEL_MAIN_XTAL=y`), so the question was whether the system timer keeps counting and the wake-up merely
overwrites it. A bench image summing the `esp_timer` advance across each sleep against the RTC span (reverted
afterwards) answered it: 5,155 sleeps, `esp_timer` moved 4.66 s against an RTC span of 522.7 s, 0.9 ms per sleep
(the awake entry and exit). The timer stops; the crystal is powered but the timer's clock is gated. The BLE
controller's own crystal-clocked sleep timer lives in the closed library and was not pursued.

### Consequences (code reading, not reproduced)

- The phone can only move a companion's clock forward, so a sleeping ESP32 companion shows the app's clock hint
  within a day.
- An idle ESP32 repeater sleeps long and often, so it likely runs +500 ppm or more (45 s/day or more). ESP32
  repeaters light-sleep by default.
- The time checks assume crystal physics: the GPS guard accepts 5 s + 100 ppm of the time since its last accepted
  time (`helpers/gps_guard.h`, guard builds); `MeshTimeSync` resets a sender's tenure beyond 150 ppm
  (`CONSISTENCY_PPM`) and refuses corrections beyond 300 ppm + 10 min (`PEDIGREE_PPM`). A light-sleeping repeater
  with GPS on its 48 h duty cycle would be about 100 s off at its next fix against a 22 s limit, and keep
  rejecting the correct time.

Open: which boards could use a 32 kHz crystal as the slow clock (`CLOCK_CONTROL_ESP32_RTC_CLK_SRC_EXT_CRYS`);
the ppm limits of the time checks; the set-time design under discussion (forward step, backward slew, a cap on
the lead), which has to cover these rates.

## 18. Server low-battery mode: eco and hibernate (2026-12-22, ADR 0020)

**Why.** A SenseCAP Solar P1 repeater stayed dead after a deep discharge although the sun had recharged it; 5 V on USB
revived it. Repeaters took no low-battery action, so they ran until the supply collapsed; the nRF52840 can lock up near
1.7 V then (Meshtastic PR 7882). Not reproduced on the P1: that needs a bench supply in place of the battery.

**Shape.** `helpers/LowBattPolicy.h` decides (no Zephyr, `UNIT-LOWB-001..007`), `app/LowBattery.cpp` acts,
`CONFIG_ZEPHCORE_LOW_BATTERY` (server roles) gates the CLI. Two entry points: `low_battery_boot()` after `loadPrefs()`,
`low_battery_tick()` at the end of each event-loop pass.

- **Hibernate is a reboot into a wait**, not a stop of the running node. The radio layer has no "off", and stopping a
  live radio, its TX thread and the GPS state machine would be a second shutdown path. At boot nothing has started yet, and
  a node that resets on a low battery takes the same path.
- **The `/lfs/shutdn` marker carries the state.** `Low Voltage` at boot means "came down to hibernate": the resume limit
  applies, not the sleep limit, else the unloaded cell reads high enough to boot and the node cycles, sending an advert each time.
  Written again on the way out, so `get pwrmgt.bootreason` tells the story. A reset during the wait loses the marker; the
  sleep limit then applies.
- **Wait:** `zephcore_usbd_wait_dtr()` with a 10 min timeout where the console is USB CDC (an opened port ends the wait at
  once), else `k_msleep()`. nRF52 VBUS alone is seen at the next check. The SoC stays in System ON idle; ESP32
  light-sleep builds sleep, other ESP32 builds only idle.
- **An unreadable battery ends the wait** (the next boot decides), so a gauge on a switched rail cannot strand a node.
- **Manual eco** ends at the resume limit once three readings have been below it, so it can be set on a full battery.
  Hibernating clears it: the node wakes above the limit.
- **Not covered:** the WiFi uplink stays up in eco (`zc_wifi_station_*` has no stop); eco does not switch RX duty cycle
  on; the display is off in hibernate but a button can still wake it.

**CPU wakes.** P1, `power_diag.conf` build, GPS off, about 62 s idle each: maintenance wakes 4 with `lowbatt` off, 4 with it
on (total 5 and 6; the extra one was a received packet). On external power the battery is still read, so the window
covers the read.

**Bench log (P1, its serial port).** CLI and eco on the release-style image: GPS off in eco, eco kept over a reboot, GPS back after `set eco off`,
wrong limits refused. The cycle on a scratch variant with fake readings, USB ignored and 5 s / 10 s intervals: eco, GPS
off, reboot, console silent for three waits, reboot, GPS on, `Shutdown: Low Voltage`, clock kept.
**On battery (P1, 1.19.2 release, 2026-12-31).** Shipped timers, cells in, USB off, driven over LoRa from a RAK4631 companion
(a bench script); the voltages were real ADC readings scaled with `set adc.multiplier`. 3250 mV:
eco after about 95 s; 3500 mV: still eco after 150 s; 3700 mV: eco off after 80 s; 3100 mV: silent within 119 s, no answer to
logins for 588 s. A USB charger connected meanwhile did nothing until the 10 min check, then the node rebooted: `source` external,
`Reset: SOFTWARE; Shutdown: Low Voltage`, clock kept.
**Wake on solar (P1, 1.19.2 release, 2027-01-01).** Same script, `sun` mode, real unscaled readings, limits set around the resting
voltage. Attempt 1 failed by its setup: a full cell (about 4173 mV at rest, resume 4191) got about 50 min of winter sun and read
4189 mV on USB afterwards. For attempt 2 the cell was drained to 4147 mV at rest (54 min at 22 dBm into a dummy load), limits
4155 / 4152 / 4172: 57 min hibernating in the dark without a wake, panel in the sun at about 12:50, answering over LoRa at
13:12:21. `source` stayed `battery` in the sun, so the panel does not count as external power and only the voltage ends the wait;
bootmv 4173, 4178 mV a few seconds later, `Reset: SOFTWARE; Shutdown: Low Voltage`, clock kept.
At the two checks before (12:52 and 13:02) the white LED blinked briefly and the node stayed silent. Probable cause, from the code
and not proven: the check in the wait reads with all loads off, the boot check reads the same limit with the GPS powered, a few mV
lower, and goes back to hibernate. It costs one short restart per 10 min while the cell sits at the resume limit, and was left as is.
Not measured: hibernate current, a real discharge, any board but the P1, forwarding refused on the
air in eco.

**Builds:** repeater on sensecap_solar, xiao_esp32s3, lora_e5_mini, xiao_nrf54l15, xiao_mg24; uplink on Heltec V3; forwarder,
room and sensor on rak4631; companion on wio_tracker_l1.
