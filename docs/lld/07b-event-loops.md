<!-- Published copy of the maintainer's working notes for this area; local bench details removed. -->
# LLD 07b: event loops and composition roots

Status: Pass A, 2026-09-24. Candidates in §6 await the architect's decisions.

Scope: the four composition roots and their event loops:

| File | Lines | Role |
|---|---|---|
| `src/main_companion.cpp` | 1376 | companion (BLE/USB transport, UI, GPS, prefs) |
| `src/main_repeater.cpp` | 856 | repeater (+ uplink variant) |
| `src/main_room_server.cpp` | 735 | room server |
| `app/main_observer.cpp` | 444 | observer (passive, MQTT, ESP32) |

The plan constraint (RESTRUCTURE_PLAN decision 5) is that loops differ by design. This LLD has to say why each
differs before it proposes any unification. It may unify only where no role's wake profile gets worse, and wakeups/sec
must be measured before and after.

## 1. Common skeleton (what all four share)

Every role runs one mesh thread that blocks in `k_event_wait(&mesh_events, MESH_EVENT_ALL, false, K_FOREVER)`, clears
what it got, and dispatches on the bits. Nothing polls. Wake sources are ISR/work-queue callbacks posting a bit:

| Source | Bit (all roles that have it) | Posted from |
|---|---|---|
| LoRa RX done | `LORA_RX` | radio driver callback |
| LoRa TX done | `LORA_TX_DONE` | radio driver callback (not observer) |
| Outbound delay expiry | `TX_DRAIN` | `tx_drain_work` (delayable, rescheduled by `tx_queued_callback`) |
| Transport input | `BLE_RX` (companion) / `CLI_RX` (servers, observer) | NUS/CDC rx → work → queue (companion); USB CLI UART ISR → byte ring, assembled and echoed on the mesh thread (servers, observer; see §9, 2026-09-27) |
| GPS state change | `GPS_ACTION` | GNSS callback (GNSS config blocks on a sysworkq semaphore, so it must run here) |
| RTC write request | `RTC_SAVE` | GPS fix callback (modem_chat context) |
| Deferred boot advert | `INIT_ADVERT` (servers) | 10 s delayable work |
| **Time-based work** | **differs per role**: see §2 | timer |

The bit *numbers* differ per file (e.g. `GPS_ACTION` is BIT(5) on the companion, BIT(4) on the servers). They are
file-local and never cross a file boundary, so the difference is harmless but pointless.

## 2. How each role schedules time-based work, and why

### 2.1 Repeater: deadline-driven (since `fe6e585`, 2026-07-28)

- One-shot `maintenance_timer`, re-armed after **every** pass by `arm_maintenance_wake()`. Delay =
  `min(msUntilNextMaintenance(), BACKSTOP 60 s)`, with a 50 ms floor.
- `msUntilNextMaintenance()` is a pure read, layered as follows:
  - `LoRaRadio`: the noise-floor sampler (every `ZEPHCORE_NOISE_FLOOR_INTERVAL_MS`, 15 s default; 5 s retry when
    blocked), a pending CAD verdict, and the 6 h CAD stats decay.
  - `Dispatcher`: the radio-stall threshold.
  - `Mesh`: the contention-tracker tick.
  - `RepeaterMesh`: the advert timers, tempradio set/revert, the lazy ACL write, the uplink status and the time-sync
    evaluation.
- `maintenanceLoop()` runs **opportunistically on every pass**. On a busy hilltop the packet wakes carry the
  maintenance, the deadlines keep moving out, and the timer almost never fires.
- **Why:** repeaters are the solar/battery nodes that run for months unattended. An idle repeater should wake only
  when something is actually due.

### 2.2 Room server: periodic, two timers (push timer since `58dbba7`, 2026-06-02)

- `housekeeping_timer`, 5 s periodic: `maintenanceLoop()` + `loop()` + UI clock/radio refresh.
- `push_timer`, 500 ms periodic: `loop()`, which drives the post push engine.
- The push engine (`RoomServerMesh::loop`, upstream text) keeps Arduino's polling shape. When `next_push` is due it
  re-arms itself to 1200 ms after a push, or to **150 ms when there was nothing to push**. It does this whenever
  `acl.getNumClients() > 0`, even with zero posts. The 500 ms timer is what actually paces it.
- **Why it differs:** there is no design reason; it is history. The room forked from the repeater and got its push
  timer (as a latency fix, commit message "drive push engine on a timer + cut delivery latency") **two months before**
  the repeater went deadline-driven. When `fe6e585` converted the repeater, the room was left on the old model. Its
  time-based work is the repeater's list plus the push engine, and the push engine has natural deadlines
  (`next_push`, per-client `ack_timeout`).
- **Cost:** 2.2 wakes/s forever, whether or not any client is logged in (the push timer is started unconditionally).
  That is ~33x the repeater's idle rate, on the same hardware.

### 2.3 Companion: periodic housekeeping, 5 s (`ZEPHCORE_HOUSEKEEPING_INTERVAL_MS`)

The 5 s block runs:
- `maintenanceLoop()`.
- The contact-dump progress watchdog (re-kicks a stranded dump).
- `msgWaitingWatchdog()` (only with a live client).
- The BLE advertising watchdog (re-enables advertising after a transient `bt_le_adv_start` failure).
- The UI refresh.
- `timeSyncTick()`.
- The low-battery auto-shutdown check.
- The v-contact battery alert.
- A fallback `process_companion_rx()` / `retry_pending_reply()`, in case a transport lost its TX-idle kick.

**Why periodic:** several of these are genuine pollers of *external* state with no deadline to arm:
- is the BLE controller still advertising?
- has the dump cursor moved?
- what is the battery voltage?

The Kconfig help already states this, and it is correct. The idle cost is 0.2 wakes/s, which is small.

**Gap found (pre-existing, not a regression):** `CompanionMesh::loop()` runs only on `LORA_RX | LORA_TX_DONE |
BLE_RX | TX_DRAIN`, **never on `HOUSEKEEPING`**. Its time-based work therefore fires only when some unrelated
packet or frame happens to wake the loop:
- the lazy contacts/channels flush (`_dirty_contacts_expiry`, `_dirty_channels_expiry`: 5 s, or 10 min for liveness);
- `BaseChatMesh`'s `txt_send_timeout`;
- `checkConnections()` keep-alive pings and expiry.

On a quiet channel with an idle app, a contact edit can sit unsaved in RAM for as long as nothing arrives, and a
power loss drops it. The same holds for keep-alive pings to logged-in servers. The live mesh hides this: RX traffic
wakes `loop()` every few seconds. Verified in `HEAD`, `HEAD~3` and `HEAD~6`: it has always been this way. The room
server does call `loop()` on its housekeeping, and the repeater does on maintenance, so the companion is the odd one out.

### 2.4 Joystick UI tick (companion, joystick boards)

`MESH_EVENT_JOYSTICK_LOOP` is commented "(50 ms)", but it is **not periodic**. It is posted on:
- key input (`enqueueKey`);
- `notify()`;
- the lock timer;
- the pending-send retry timers;
- the channel-feedback timers.

The comment is stale.

### 2.5 Observer: status timer, 300 s

It only listens: no TX, so there is no TX_DONE, TX_DRAIN or push work (radio maintenance since 2026-11-26, below). The loop handles LoRa RX (forwarded
to MQTT), the CLI, a 300 s status publish plus `timeSyncTick()`, and the MQTT-connect event. **Why it differs:** it has
none of the others' time-based work. It is ESP32/WiFi only, so the MQTT stack's own wakes dominate its power budget
anyway. No change proposed.

**2026-11-26: the observer runs radio maintenance.** It never called `Dispatcher::maintenanceLoop()`, so the
noise floor was never sampled (`getNoiseFloor()` stayed 0 and CoreScope showed 0 for every ZephCore observer for
the whole retention window) and the AGC watchdog (removed 2026-12-21), image recalibration and radio-stall flag never ran. The loop now
runs `maintenanceLoop()` on every pass and arms a one-shot `maintenance_timer` (`MESH_EVENT_MAINTENANCE`) for
`msUntilNextMaintenance()`, with the servers' 50 ms floor and no backstop (the noise-floor deadline is always
pending). CAD probing stays off: the observer never calls `setCadParams()`, so `cadMaintenance()` returns at once.
Idle wakes: the 15 s noise-floor deadline plus the 300 s status, about 0.07/s.

### 2.6 KISS modem: deadline-driven, no backstop (2026-10-15, PR #109)

`src/main_kiss_modem.cpp`. Wake bits: `LORA_RX`, `LORA_TX_DONE`, `CLI_RX` (host bytes, posted from the
`ZephyrUartStream` ISR), `HOST_TX_IDLE` (role bit: the UART TX ring drained) and `MAINTENANCE` (one-shot timer).
Each pass runs `KissModem::loop()` twice (the TX state machine takes one step per call; the second takes the step
the first made due), drains `recvRaw()` while the host output is not backed up, then the radio maintenance the
Dispatcher would run (`triggerNoiseFloorCalibrate(0)`, `cadMaintenance()`, `radioMaintenance()`). The timer is armed
for `min(KissModem::msUntilNextTx(), LoRaRadio::msUntilNextMaintenance())`, 1 ms floor, stopped when both are idle.
`msUntilNextTx()` is per state: the slot boundary in WAIT_CLEAR (the channel-clear test has no event), the slot or
TXDELAY remainder, the airtime bound in SENDING, and nothing once that bound has passed (TX-done is an event) or
while TX_DONE waits for host space (`HOST_TX_IDLE`). Radio packets wait in the driver while the host is slow, and
`HOST_TX_IDLE` resumes the drain. There is no 60 s backstop: nothing in this role is due without an event or a
deadline.
Protocol v2 (2026-11-08) adds no deadline: a SetFemState held for a TX is applied in the `loop()` that queues
TxDone (`LORA_TX_DONE`), and a FEM reply waiting for host space goes on `HOST_TX_IDLE`. SetRxBoostedGain drains
received packets first through the same `drain_rx()` the loop uses. Upstream's 32 s AGC timer is not ported (LLD 07
§17), so the loop still has nothing periodic of its own.

## 3. Wake profile baseline (analytic, idle: no traffic, no client, no UI input)

| Role | Periodic wake sources | Idle wakes/s |
|---|---|---|
| Repeater | noise-floor deadline 15 s (backstop 60 s never binds) | **~0.067** |
| Room server | housekeeping 5 s + push 500 ms | **2.2** |
| Companion | housekeeping 5 s | **0.2** |
| Observer | noise-floor deadline 15 s + status 300 s (since 2026-11-26, §2.5) | **~0.07** |

Under traffic every role also wakes once per RX, TX-done and TX-drain event. That part is the same for all roles and
is not affected by any candidate below.

These figures are analytic, read from the timer periods. The plan asks for a measurement, and today no build can report
wakes. S7b-00 adds the counter, and Pass B measures before and after on the bench.

## 4. Composition-root duplication

Diffing `main_repeater.cpp` against `main_room_server.cpp` with role names normalised gives **275 differing lines out
of 1591**, so roughly 600 lines are the same text twice. The duplicated parts are:
- the USB CLI UART ISR, line assembly and `cli_cmd_queue`;
- `process_cli_commands`;
- the radio callbacks and the `tx_drain` work;
- the GPS callbacks, fix handling and RTC save;
- the deferred initial advert;
- the datastore/identity boot sequence;
- the banner/print helpers.

The real differences are:
- the mesh class;
- the loop's time-based scheduling (§2.1 vs §2.2);
- the UI refresh (the repeater has `refresh_repeater_ui_radio_state`, the room an inline `ui_set_radio_params`);
- the repeater's uplink/WAKE hooks.

The companion (BLE/USB transport, UI, prefs, v-contact) and the observer (MQTT/WiFi) have genuinely different glue and
share only the radio and GPS callbacks.

Upstream Arduino has a small `main.cpp` per role, and those duplicate each other too. Our duplication is Zephyr glue,
not upstream text, so consolidating it costs no porting tax.

## 5. What unification can and cannot mean

- **Servers (repeater + room): one loop.** After S7b-01 the room has exactly the repeater's scheduling model, with
  one more deadline source (the push engine). Both loops, and most of the glue, can then be one shared implementation
  parameterised by the mesh class. The wake profile improves for the room and is unchanged for the repeater.
- **Companion: same skeleton, different tick.** Moving the companion to deadlines would need a backstop short enough
  for its pollers (≤5 s for the adv watchdog to stay as responsive), so the gain would be ~0.2 → ~0.2 wakes/s:
  nothing. Keep its periodic tick, and fix the §2.3 gap.
- **Observer:** leave it alone.

## 6. Candidates

| ID | Change | Wake profile | Arduino impact | Risk | Recommendation |
|---|---|---|---|---|---|
| **S7b-00** | Loop wake counter: count every `k_event_wait` return, per role, plus per-bit counts; `get loop.wakes` on the CLI (companion via 0x42). Behind `CONFIG_ZEPHCORE_LOOP_WAKE_STATS`, default n, on in `debug.conf`. | none (instrumentation) | none | nil | **Yes**: required for the before/after measurement the plan mandates. |
| **S7b-01** | Room server deadline-driven, the repeater's model. Drop `housekeeping_timer` and `push_timer`, use `arm_maintenance_wake()`, and run `maintenanceLoop()` opportunistically every pass. Add `RoomServerMesh::msUntilNextMaintenance()`: the repeater's item list, plus the push engine. The push engine is due at `next_push` while some client is pushable (a posted, unsynced post not by that client, `pending_ack == 0`, `push_failures < 3`), at the soonest `ack_timeout` while a push is in flight, 1 s while a post waits out `POST_SYNC_DELAY_SECS`, and otherwise idle. `loop()` stays upstream text; only a Z function is added. | room idle **2.2 → ~0.07/s**; push latency no worse (exact `next_push` instead of the 500 ms grid) | none (`loop()` untouched) | medium: a wrong push deadline delays posts up to the 60 s backstop. Covered by `room_ack_test.py` + a post-latency check. | **Yes** |
| **S7b-02** | Companion: run `companion_mesh_ptr->loop()` on `HOUSEKEEPING` too (as room and repeater already do on their time ticks), so the lazy flush, keep-alives and send timeout fire within ≤5 s on a quiet channel. | none (same wakes) | converges (upstream's loop runs these continuously) | low | **Yes**: fixes the §2.3 gap. |
| **S7b-03** | Shared server composition root: one `src/main_server.cpp` for repeater and room (the role picked by the existing `ZEPHCORE_ROLE_*`), holding the ~600 duplicated lines and the one loop from S7b-01. Role specifics (mesh class, UI refresh, uplink/WAKE) go behind a few small hooks in `app/`. Needs S7b-01 first. | none beyond S7b-01 | none | medium: large move. Proof is the same method as slice 7: goldens + remote admin + `room_ack_test` + scope test on both roles, and per-function disasm where the code only moved. | **Yes, after S7b-01** |
| **S7b-04** | One shared `include/mesh_events.h` with the common bit assignments (LORA_RX, TX_DONE, TX_DRAIN, GPS_ACTION, RTC_SAVE, INIT_ADVERT, MAINTENANCE/HOUSEKEEPING); role-only bits are numbered after them. | none | none | nil | Yes, folded into S7b-03 |
| **S7b-05** | Companion deadline-driven. | ~0 gain (§5) | none | medium | **No**: document and keep periodic. |
| **S7b-06** | Doc/comment fixes: the joystick "(50 ms)" comment; the `ZEPHCORE_HOUSEKEEPING_INTERVAL_MS` help (companion-only after S7b-01, `depends on` narrowed); the CLAUDE.md "Event-Driven Main Loop" section (names only the companion and repeater, and still shows `k_event_set`); ARCHITECTURE.md. | none | none | nil | Yes |

Order for Pass B:
1. S7b-00: build and measure the baseline on the bench (RAK companion, T1000-E repeater and room).
2. S7b-02.
3. S7b-01: measure again.
4. S7b-03 + S7b-04.
5. S7b-06.

The role switches wipe the T1000-E. The export/import rule applies (0x17 before, 0x18 after).

## 7. Open questions for the architect

1. S7b-03 shape: one `main_server.cpp` with role `#if`s, or a shared `server_main_common.{h,cpp}` that the two
   existing mains call into (smaller diff, keeps two entry files)? Recommendation: **one `main_server.cpp`**. The two
   loops become identical after S7b-01, so two files would just hold the same loop twice.
2. S7b-00 exposure: debug-only (recommended), or always compiled so field nodes can report wake rates? Always-on costs
   ~40 B RAM and a few instructions per wake.

## 8. Decisions (architect, 2026-09-24)

- Approved: S7b-00, S7b-01, S7b-02, S7b-03 + S7b-04, S7b-06. S7b-05 rejected as recommended.
- S7b-03 shape: **shared common + two mains** (`server_main_common.{h,cpp}` called from the existing
  `main_repeater.cpp` and `main_room_server.cpp`), not one `main_server.cpp`.
- S7b-00: debug builds only (`CONFIG_ZEPHCORE_LOOP_WAKE_STATS`, default n, on in `debug.conf`; measurement builds
  pass it with `-D` on the release config so logging does not skew the numbers).
- Also approved: `get acl` prints like upstream: the list goes into the reply text on the USB console (local only),
  so it works on release builds.

## 9. Implementation log (Pass B, 2026-09-24)

Everything approved in §8 is implemented, built for all 10 role/board variants (no new warnings) and hardware-verified
on the T1000-E, with the RAK4631 as the client.

**Scope check (added in Pass B, architect-approved):** while sharing the server code, three places where the room
lagged the repeater were converged instead of preserved behind hooks:
- The default name is now `Room-<device id>`. The room compared against "Room", but the datastore default is
  "Repeater", so rooms stayed named "Repeater".
- `display.rotate` / `input.rotate` are applied at boot.
- The repeater's live-radio UI refresh is used, including after each CLI command.

| Item | What landed |
|---|---|
| S7b-00 | `helpers/LoopWakeStats.h` (header-only), `CONFIG_ZEPHCORE_LOOP_WAKE_STATS` (default n, on in `debug.conf`), `get loop.wakes` in `CommonCLI`, a note call in the companion, repeater and room loops. Tool: a bench script. |
| S7b-01 | `RoomServerMesh::msUntilNextMaintenance()` (the repeater's item list) + `msUntilNextPush()`. That is the later of `next_push` and the moment a client has something: a push can go, an in-flight push reaches `ack_timeout`, or a post clears `POST_SYNC_DELAY_SECS`. The push engine only acts once `next_push` has passed, so an earlier deadline would be a wasted wake. `housekeeping_timer` + the 500 ms `push_timer` are gone. `ZEPHCORE_MAINTENANCE_BACKSTOP_MS` now covers the room; `ZEPHCORE_HOUSEKEEPING_INTERVAL_MS` is companion-only. |
| S7b-02 | The companion runs `loop()` on `HOUSEKEEPING` too. |
| S7b-03 | `src/server_main_common.{h,cpp}`: CLI transport, radio/GPS/RTC glue, the loop, and the boot sequence. Derived mechanically from `main_repeater.cpp`; `ServerRole` carries the role's name, name prefix, mesh pointers and four function pointers (`loop`, `begin`, `handleCommand` and `noteGPSTimeSync` are not virtual). `main_repeater.cpp` / `main_room_server.cpp` are 34 lines each: the mesh object, the `ServerRole`, and `main()`. The two files together went from 1591 lines to 995. The hardware singletons became globals, safe because the mesh constructors only store references. The room now also has the `WAKE` callback, which nothing posts. |
| S7b-04 | `src/mesh_events.h`: bits 0-6 shared (LORA_RX, TX_DONE, BLE_RX/CLI_RX, HOUSEKEEPING/MAINTENANCE, GPS_ACTION, TX_DRAIN, RTC_SAVE); role bits from `MESH_EVENT_ROLE_BASE` (7). The companion and observer bits were renumbered onto it; the servers' numbers are unchanged. |
| S7b-06 | Joystick "(50 ms)" comment, both Kconfig helps, the CLAUDE.md event-loop section, ARCHITECTURE.md tree + room entry, the CLI doc (`get loop.wakes`, `get acl`). |
| get acl | Upstream text in both roles: `Serial.println` / `printf` / `mesh::Utils::printHex(Serial, …)`. `helpers/compat/Serial.h` (`ConsoleSerial`, output only; the object lives in `server_main_common.cpp` on the USB console), `Print::println`, and upstream's `Utils::printHex` restored (removes a `// ZEPHCORE:` fence from `Utils.h`). The server CLI now ends the echoed line *before* running a command, so direct console output starts on its own line; every other command's bytes are unchanged (checked raw). |

**Wake profile (measured, T1000-E, bench channel, idle, 300 s windows, `wake_measure.py`):**

| Role | Before | After |
|---|---|---|
| Companion | 0.197/s | 0.203/s (same 5 s tick) |
| Repeater | 0.080/s | 0.080/s |
| Room, 0 clients | 2.203/s | **0.080/s** |
| Room, 1 client logged in | 2.200/s | **0.070/s** |

No role got worse; the room is down ~27x. Before, 2.0/s of the room's wakes were the push timer (bit 6).

**Proofs:**
- **Repeater code move.** Cross-object disassembly, `main_repeater.cpp.obj` (w0) against `server_main_common.cpp.obj` (w2): 16 functions identical. `get_battery_mv` and `gps_fix_callback` differ only in the relocation name (a file-local `static` object became a global). The rest differ only by the intended `ServerRole` indirection (`arm_maintenance_wake`, `refresh_ui_radio_state`, `mesh_set_leds_disabled`, static init, `main` → `server_main`).
- **Goldens.**
  - Companion 150/150 and repeater 148/148: 0 differences.
  - Room 152: 3 differences, all the approved name fix (`Repeater` → `Room-<node id>`); 0 after the CLI-ordering change.
  - Companion protocol 133: 2 differences, both RF state. A node heard on the bench channel between the runs added a contact and a queued message.
- **Room.** `remote_admin_test` 7/7; `room_ack_test` PASS (1 push).
- **Repeater.** `remote_admin_test` PASS; `scope_test` PASS once `zctest` is defined again (the role-switch wipe removes regions).
- **`get acl`.** It prints `ACL:` / `03 <node id>…` on both roles.
- **S7b-02 behaviour.** a bench script adds a contact, stays idle for 8 s, then resets through the 1200-baud touch, which gives the main loop no turn. The pre-7b image **loses** the contact; the new image keeps it, at 8 s and at 12 s.

**Sizes (rak4631 vs post7a):**
- Repeater: flash +476 B, RAM 0.
- Room: flash +1188 B, RAM 0.
- Companions: flash flat, RAM 0.

**Follow-ups (not done):**
- ~~`hasPendingWork()` dead in both server roles~~: removed 2026-09-24 at the architect's request (a `// ZEPHCORE:` fence in `RepeaterMesh` marks the gap against upstream, where `main.cpp` gates sleep on it). Both T1000-E images are byte-identical to before (pinned epoch, `zephyr.bin` sha256).
- The room's default-name bug also means existing rooms still named "Repeater" will rename themselves to `Room-XXXX` on first boot of this build. That is intended, but worth a release note.

### 9.1 Console single writer (2026-09-27)

Found feeding a `packet_logging.conf` repeater to mctomqtt. The server CLI assembled and echoed bytes in
`cli_rx_work_fn` on sysworkq, which preempts the mesh thread, so a keystroke from the host landed inside a
packet-log line (`hash=0000000ver000000023`). Now (`src/server_main_common.cpp`):
- The UART ISR only fills `usb_ring_buf` and posts `CLI_RX`. When the ring is full it disables RX and sets
  `cli_rx_paused` instead of dropping; the loop re-enables RX after draining, so the host is NAKed, never cut.
- The loop runs `cli_rx_bytes()` (assembly + echo), and `process_cli_commands()` after **each** finished line, so a
  pasted block (`region load`) never overflows the 4-deep `cli_cmd_queue`. The observer already worked this way.
- Packet-logging builds only: `zc_console_line_start()` (declared in `helpers/PacketLog.h`, defined by each role's
  main, a no-op on the companion) ends a half-typed echoed command with `\r\n` before a packet line, and
  `cli_echo_resume()` reprints the partial on the next keystroke. Every packet line starts at column 0.

This is DESIGN R6.5. Bench (T1000-E receiving, XIAO S3 sending zero-hop bursts, a host typing `ver` throughout):
echo moved only, 61/150 RAW lines prefixed; full fix, 0 malformed at SF7 BW62.5 (150 short, 60 max-length) and
BW500 (300). Builds: observer, room, repeater, companion, healthcheck, nRF54L15, XIAO nRF52840; host tests 114/114.
Production repeater/room images change only by the echo moving thread and the RX pause; the column-0 code is
compiled out without `CONFIG_ZEPHCORE_PACKET_LOGGING`.

## 10. Sensor role (2026-12-14)

The sensor (`src/main_sensor.cpp`, ADR 0017) is a third `ServerRole` on `server_main_common.cpp`: the server loop, no
timer of its own. `SensorMesh::msUntilNextMaintenance()` (fenced) folds in, besides the room server's list (adverts,
temp radio, ACL flush, time sync): the next sensor read, in RTC seconds as `loop()` tests it (`last_read_time +
sensor.interval`), and the head of the alert queue. Upstream's `loop()` steps one ACL contact per pass while the head
alert's `send_expiry` has passed ("next contact tested in next ::loop()"); that is a zero deadline here, so the queue
walks its contacts in consecutive passes instead of one per unrelated wake. Idle with no alert queued, the sensor wakes
once per read (60 s by default) plus the shared items.

## 11. Low-battery check (2026-12-22)

`low_battery_tick()` runs at the end of every server pass, before `arm_maintenance_wake()`. It reports no deadline: with
`lowbatt` or manual `eco` on it reads the battery when 30 s have passed since the last reading, on whatever wake comes
next. An idle repeater wakes for the radio probe (15 s by default); with `probe.interval 0` the 60 s backstop bounds
it, so three readings take at most about 3 minutes. LLD 13 §18.

## 12. Servers flush the lazy ACL save before going down (2026-12-24)

ACL changes are written 5 s after the first one (`dirty_contacts_expiry`); only an admin login on a repeater or sensor is
written at once. A clean reboot or power-off inside those 5 s lost them, because `zephcore_persist_before_off()` was the weak
no-op on servers. `server_main_common.cpp` now provides it, as `main_companion.cpp` does: on the main thread (or before the
loop runs) it calls `ServerRole::flush_pending` directly; from another thread it posts `MESH_EVENT_PERSIST` and waits up to
5 s for the main loop. The CLI reboots are the usual case for that, since `CommonCLI` runs them from the system work queue. Each role's
`flushPendingWrites()` saves only if a save is waiting; the forwarder asks both sides, which share one ACL.

After `erase`, a waiting save can write an ACL onto the fresh volume, as the lazy timer already could. It does not survive: the
next boot finds neither prefs nor identity (`hasRoleData()`) and formats again.

**Not covered:** the dead-pair filter's learned table is saved up to 60 s after a pair died or revived and otherwise at most every
6 h, so a clean reboot still loses that much learning; it is learned again. The observer and the KISS modem defer nothing. No
host test (none of these files build on the host) and not run on hardware.
