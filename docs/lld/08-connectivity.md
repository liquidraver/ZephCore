<!-- Published copy of the maintainer's working notes for this area; local bench details removed. -->
# LLD 08: connectivity (companion transports, WiFi/MQTT, OTA)

Status: Pass A, 2026-09-24. Candidates in §6 await the architect's decisions.

**Architect's direction (2026-09-24):** the end state is a companion reachable over **BLE + USB + WiFi at the
same time**, and upstream is working toward WiFi + BLE companions. Refactor toward that.

## 1. Scope

| Area | Files | Lines |
|---|---|---|
| BLE (NUS, pairing, adv, DFU, TX queue, interface arbitration) | `adapters/ble/ZephyrBLE.{h,cpp}` | 1729 |
| Wired companion (USB CDC or plain UART, text CLI) | `adapters/usb/ZephyrCompanionUSB.{h,cpp}` | 674 |
| USBD lifecycle, DTR, 1200-baud DFU (all roles) | `adapters/usb/ZephyrUSBCDC.{h,cpp}` | 347 |
| UART companion for boards without BT (STM32WL) | `adapters/transport/SerialCompanionTransport.c` | 513 |
| TCP companion (native Linux) | `adapters/transport/LinuxTCPTransport.c` | 611 |
| Framing constants | `adapters/transport/companion_framing.h` | 38 |
| WiFi station + SNTP (observer, repeater uplink) | `adapters/wifi/ZephyrWiFiStation.{h,c}` | 285 |
| MQTT publisher (observer, repeater uplink) | `adapters/mqtt/ZephyrMQTTPublisher.{h,c}` | 584 |
| WiFi AP + HTTP OTA (servers) | `adapters/ota/wifi_ota.{c,h}` | 815 |
| BLE OTA, MCUmgr SMP (ESP32 companions, §23) | `adapters/ota/ble_ota.{c,h}`, `boards/common/ble_ota.conf` | 230 |
| Companion glue | `src/main_companion.cpp` (transport routing), `app/CompanionMesh` (`_write_cb`, `_push_cb`) | — |

## 2. Upstream's shape (the target)

Since `e672679d` (2026-07-19, "refactored companion interfaces to allow for multiple active connection modes"),
upstream's companion talks to exactly one `BaseSerialInterface* _serial`:

```
BaseSerialInterface   enable() disable() isEnabled() isConnected() loop()
                      isWriteBusy() writeFrame(src,len) checkRecvFrame(dest)
  ├─ SerialBLEInterface      (esp32 / nrf52 / rp2040)
  ├─ SerialWifiInterface     (TCP server, WiFi)
  ├─ SerialEthernetInterface
  ├─ ArduinoSerialInterface  (USB or hardware serial)
  └─ MultiSerialInterface    up to 4 of the above: writeFrame goes to EVERY enabled interface,
                             checkRecvFrame reads from whichever has a frame, isConnected = any
```

`companion_radio/main.cpp` does `addInterface(InterfaceType::Bluetooth, &ble)`, `…WiFi…`, `…USB…`, then
`the_mesh.startInterface(interface_manager)`. MyMesh calls `_serial->writeFrame` 55 times and
`isConnected` 10 times. Recent WiFi work sits on top of this: the Pico W WiFi+BLE PR #3357, `wifi.enabled` /
`get wifi.status` / `get wifi.ip`, and the `ENABLE_WIFI_INTERFACE` flag. BLE + WiFi + USB at once is a build
flag there, not a design change.

## 3. Our shape today

```
CompanionMesh ──_write_cb/_push_cb──► main_companion.cpp ──┬─► zephcore_ble_send()             (BLE queue)
                                                           └─► zephcore_usb_companion_write_frame() (USB ring)
                         routing: 8 sites test zephcore_ble_get_active_iface() == ZEPHCORE_IFACE_USB
```

- **`zephcore_ble_*` is really the companion transport API, not a BLE API.** It carries:
  - the frame queues (`ble_send_queue`, `ble_recv_queue`);
  - the active-interface arbitration (`zephcore_ble_iface_try_claim`, first come first served, BLE or USB);
  - the congestion and overflow state.
  `SerialCompanionTransport.c` and `LinuxTCPTransport.c` are "drop-in `zephcore_ble_*` providers", chosen by CMake
  at link time, and each reimplements all 22 functions. ZephyrCompanionUSB borrows BLE's recv queue and claim.
- **The send queue is written out three times.** BLE, Serial and TCP each carry their own copy of the queue, the
  congestion flag, a one-slot overflow for pushes (≥0x80), the "lossless responses (<0x80) are never dropped"
  rule, and the 250 ms retry work. The comments say "mirrors ZephyrBLE.cpp" and "mirrors LinuxTCPTransport.c".
  USB has its own TX ring with drain-callback backpressure.
- **There are two UART companion implementations.** ZephyrCompanionUSB already runs over a plain UART (the
  `zephcore,companion-uart` chosen node, `CONFIG_ZEPHCORE_COMPANION_SERIAL`, e.g. Heltec V3 over CP2102) and calls
  SerialCompanionTransport "legacy". SerialCompanionTransport survives only because boards without BT (STM32WL)
  have no `zephcore_ble_*` provider for ZephyrCompanionUSB to borrow queues from.
- **The TCP transport runs on Zephyr sockets** (`zsock_*`), not host POSIX. The same code would serve a WiFi
  companion on ESP32.
- **Only two transports at a time**: BLE plus one wired, exclusive, first to claim wins. There is no slot for a third
  (WiFi), and the claim logic lives inside the BLE adapter.
- **ZephyrBLE.cpp holds seven concerns:**
  - GATT layout versioning and Service Changed (~220 lines);
  - interface arbitration;
  - the NUS service;
  - buttonless DFU (~90);
  - pairing and security;
  - advertising and connection parameters;
  - the TX queue and drain.

  Most of it is hardware-validated behaviour (iOS SC pairing, Android connect-from-app, congestion under
  contact dumps; see the maintainer's notes). It must move, not be rewritten.

## 4. Servers: WiFi, MQTT, OTA

- `ZephyrWiFiStation` + `ZephyrMQTTPublisher` serve the observer and the repeater uplink. They are small and
  single-purpose, and the MQTT thread keeps the socket off the mesh thread. The station's API takes
  `ObserverCreds`, which is observer-specific naming for what is just SSID and password. A WiFi companion needs
  the same station.
- **2026-10-09:** the station takes a power-save flag. The observer and the uplink run with WiFi modem sleep
  (the driver default); the WiFi companion still requests power save off, because BLE + WiFi + TCP under power
  save was only spiked, not validated. The MQTT publisher reports its session to the station
  (`zc_wifi_station_session_up()`), which on light-sleep builds releases the SoC sleep block while the session
  is up. Mechanism, bench numbers and the companion spike: LLD 13 §12. Same day: the publisher pings a quarter
  of the keepalive early instead of relying on `mqtt_live()`, which lost a race against a broker enforcing the
  keepalive exactly (an idle session dropped every 120 s).
- **2026-11-26: status JSON counters.** `helpers/MeshcoreJson.h` adds `packets_recv` (CRC-good receptions) and
  `packets_sent` to `stats`. CoreScope computes `recv_error_rate` as Δrecv_errors / (Δpackets_recv +
  Δrecv_errors) between two status messages (`cmd/server/db.go`) and leaves it null without `packets_recv`, which
  is why the error chart was empty for every ZephCore node. The observer also fills `tx_air_secs` /
  `rx_air_secs` from the Dispatcher totals (it sent 0) and gets a real `noise_floor` (LLD 07b §2.5). Pinned by
  UNIT-MQTT-001. Survey that found it: the maintainer's notes.
- `wifi_ota` runs its own AP and HTTP server for MCUboot slot-1 uploads. It is a separate mode, and only the
  servers use it. No structural issue. ESP32 companions write slot 1 over BLE instead (`ble_ota`, §23, 2026-10-26).
  ESP32 repeaters with an SX126x can also receive it over GFSK radio (`start gdfu`, §30, 2026-12-22).
- `ZephyrUSBCDC` (USBD init, DTR, 1200-baud DFU) is shared cleanly by every role.

## 5. Behaviour question the design forces: broadcast or exclusive?

| | Upstream `MultiSerialInterface` | ZephCore today |
|---|---|---|
| Two apps connected (phone on BLE, PC on USB) | both receive every frame; commands from either are served | the first claimant owns the session; the other is ignored until release |
| Contact dump, offline-queue sync | goes to all connected | goes to the owner |
| Write return | `len` only if **every enabled** interface accepted | per active transport |

Upstream's return rule is a trap for us. BLE and WiFi return 0 when not connected, so one enabled-but-idle
interface makes every broadcast write report failure. Upstream mostly ignores the return. We rely on it for
lossless responses (the retained-reply retry in `main_companion`). A converged `MultiSerialInterface` would
therefore need one fenced change: count only **connected** interfaces.

The text CLI on USB stays ZephCore-only. It lives inside the USB interface, which reports `isConnected() == false`
and swallows binary frames while in text mode, the same rule `main_companion` enforces today.

## 6. Candidates

| ID | Change | Arduino impact | Risk | Recommendation |
|---|---|---|---|---|
| **S8-01** | Port `BaseSerialInterface.h` + `MultiSerialInterface.h` verbatim (Shared list; `Arduino.h` → compat), plus the one fence in §5 (writes count connected interfaces only). | converges | low | **Yes** |
| **S8-02** | `ZephyrBLEInterface : BaseSerialInterface`, a thin C++ class over ZephyrBLE. The hardware-validated internals stay put; the interface arbitration and the "shared" queues leave the BLE file. | converges | medium (BLE) | **Yes** |
| **S8-03** | `ZephyrSerialInterface : BaseSerialInterface` over ZephyrCompanionUSB, covering the CDC and UART backends and the text CLI. **Retire `SerialCompanionTransport.c`** (−513 lines): a no-BT board registers just this interface on its UART. | converges | medium (STM32WL is build-only here, untested on HW) | **Yes** |
| **S8-04** | `ZephyrTcpInterface : BaseSerialInterface` from LinuxTCPTransport (Zephyr sockets). Native Linux uses it now, and it is the WiFi companion's interface later (upstream `SerialWifiInterface` role). | converges | low (native_sim build-only) | **Yes** |
| **S8-05** | One shared frame TX queue (queue, congestion, overflow slot, lossless rule, retry) used by BLE and TCP, in place of the three copies. | none | low | **Yes**, folded into S8-02/04 |
| **S8-06** | `CompanionMesh` holds `BaseSerialInterface* _serial` and has upstream's `startInterface()`. `main_companion` registers the interfaces in a `MultiSerialInterface`; the `_write_cb`/`_push_cb` plumbing and the 8 `active_iface == USB` branches go. Wake stays event-driven: interfaces post `MESH_EVENT_BLE_RX` / TX-idle as today, and `checkRecvFrame` is drained on that event. | converges (slice 6 kept callbacks; this finishes it) | medium-high | **Yes, after S8-01..05** |
| **S8-07** | Arbitration policy (§5): **(a)** upstream broadcast, or **(b)** keep exclusive first-claim as a ZephCore policy in a `MultiSerialInterface` subclass. | (a) converges, (b) diverges | (a) behaviour change for two-app setups | **(a)**: your decision |
| **S8-08** | WiFi companion: a `ZEPHCORE_COMPANION_WIFI` Kconfig registers `ZephyrTcpInterface` over `ZephyrWiFiStation` on ESP32 companions. The station API takes SSID/password instead of `ObserverCreds`. Upstream's `wifi.ssid` / `wifi.pwd` / `wifi.enabled` / `get wifi.status` / `get wifi.ip`. Needs new prefs fields (slice 9's layout work) and costs ~107 KB DRAM on S3 (`memory/wifi-ota-companion-feasibility.md`: PSRAM boards easy, no-PSRAM S3 needs trims). | converges | medium, and a feature | **Structure in slice 8, feature after slice 9** |
| **S8-09** | Split ZephyrBLE.cpp by concern. GATT layout/Service Changed and buttonless DFU go to their own files; code moves only. | none | low | Yes |
| **S8-10** | Nothing for MQTT, OTA or ZephyrUSBCDC. | — | — | Leave |

Order for Pass B: S8-09 (pure move, disassembly proof) → S8-01 → S8-05 → S8-02/03/04 → S8-06/07 → S8-08 hooks.

## 7. Verification plan and gap

- **USB companion:** the golden CLI test and `companion_proto_test.py` (133 steps), on the RAK and the T1000-E, old
  image against new.
- **Native Linux TCP:** build only. STM32WL UART: build only (no board on the bench).
- **Two transports at once:** USB app plus a second USB/TCP client is not possible on the bench. BLE plus USB needs a
  phone.
- **BLE is the gap.** This PC has `bleak` but no Bluetooth adapter, so BLE regression (connect, pairing, contact
  sync, congestion) needs **you with the app on a phone**, or a USB BT dongle, which would let me script it. S8-02
  and S8-06 should not be called done without that.

## 8. Open questions for the architect

1. S8-07: upstream broadcast (recommended, converges), or keep exclusive first-claim?
2. S8-08: build the WiFi companion now, or only the structure now and the feature after slice 9 (recommended)?
3. BLE verification: will you test with a phone after Pass B, or can a BT dongle be attached to this PC?

## 9. Decisions (architect, 2026-09-24)

- S8-07: **upstream `MultiSerialInterface` only**: broadcast to every connected interface, no exclusive
  first-claim policy (option a).
- End goal: **WiFi everywhere** a board can carry it, alongside BLE and USB.
- BLE verification: the architect is attaching a BLE dongle to the bench PC, so BLE regression can be scripted
  (`bleak`).
- Approved for Pass B: S8-01..06, S8-09, and **S8-08 in full** (WiFi companion now, with its prefs fields, the
  upstream wifi CLI and board enablement; the prefs part goes ahead of slice 9).

## 10. Implementation log (Pass B, 2026-09-24)

| Item | What landed |
|---|---|
| S8-09 | `ZephyrBLE.cpp` split: `ble_gatt_layout.cpp` (layout versioning, Service Changed; five `ble_gatt_layout_*` hooks) and `ble_dfu.cpp` (buttonless DFU, through `zephcore_ble_dfu_request()`); `ble_internal.h`. Proof: static GATT service order (`_1_gatt_svc`, `_2_gap_svc`, `dis_svc`, `secure_nus_svc`, `secure_nus_svc_dfu`) and attribute counts identical in the ELF, so handles are unchanged; 53 functions identical by cross-object disassembly, the rest differ only where helpers used to be inlined. +160 B flash, RAM 0. |
| S8-01 | `helpers/BaseSerialInterface.h`, `helpers/MultiSerialInterface.h` upstream text (Shared); `helpers/compat/Arduino.h`. Fence: writes go to connected interfaces only, 0 when none. |
| S8-05 | `adapters/transport/frame_txq.{h,c}`: the send queue, congestion (full on, 1/3 off), 2/3 busy mark, one-slot push overflow with a 250 ms retry, the lossless rule. Replaces the three copies (BLE, Serial, TCP). |
| S8-02 | ZephyrBLE: no interface arbitration (no USB rejection, claims, releases), its own `zephcore_ble_recv()`, `zephcore_ble_is_write_busy()`, frame_txq; `zephcore_ble_set_enabled()` before `start()` only records the wish. `ZephyrBLEInterface`. |
| S8-03 | ZephyrCompanionUSB: own 4-deep recv queue, a session (first traffic, ends on DTR drop; binary vs text), the shared `companion_link_cbs`; no claim, no BLE disable/hand-off. `ZephyrSerialInterface` (busy only while connected: MultiSerialInterface asks every enabled one). **`SerialCompanionTransport.c` deleted**: the LoRa-E5 uses the UART backend (`zephcore,companion-uart = &usart1`; Kconfig defaults `ZEPHCORE_COMPANION_SERIAL` for a no-BT board naming that node). |
| S8-04 | `TcpCompanionTransport.{h,c}` from `LinuxTCPTransport.c` (deleted): own API, frame_txq, enable/disable, `ZEPHCORE_TCP_PORT` (was `ZEPHCORE_LINUX_TCP_PORT`). `ZephyrTcpInterface`. |
| S8-06 | `CompanionMesh::startInterface()` / `_serial` (upstream); `sendPush` builds the frame itself (was main's `push_callback`). `app/CompanionSerial.h` wraps the MultiSerialInterface with the one-slot lossless reply retention (was main's `pending_reply` msgq); a reply is not held when nobody is connected. main_companion: transports registered as upstream's main.cpp does; `MESH_EVENT_LINK` + counted up/down edges, session cleanup on the main thread only when the last client leaves (was on the BT thread, per transport); contact pump = `while (!isWriteBusy()) continueContactIteration()`. `CompanionMesh`/UI BLE calls guarded by `CONFIG_BT`. |
| S8-07 | Upstream broadcast semantics (architect). With two apps attached, a reply to one also reaches the other. |
| S8-08 | `CONFIG_ZEPHCORE_COMPANION_WIFI` (`boards/common/wifi_companion.conf`, auto-added for `capabilities: wifi: true`), `app/CompanionWifi.cpp` (upstream wifi.* CLI, station start at boot), `ZephyrWiFiStation` takes SSID/password strings + `zc_wifi_station_ip()`, SNTP optional. Prefs: `wifi_ssid[33]`, `wifi_pwd[64]`, `wifi_enabled` in every companion build (file 174 → 272 B; buffers 320 B). PSRAM boards: WiFi heap and net buffers in PSRAM (Kconfig choice override ahead of `Kconfig.zephyr`) and the `CompanionMesh` object in `.ext_ram.bss` (zeroed by SoC boot before constructors). Declared on 8 boards. |

**Verification:**
- Builds: the 10-build role matrix + nRF54L + MG24 companions, no new warnings; native Linux (femtofox preset) in WSL; 16-board ESP32 WiFi trial matrix.
- Sizes: server images byte-identical in size; nRF52 companions +720–790 B RAM (the USB recv queue); LoRa-E5 −2.3 KB RAM; Heltec V3 companion −40 B DRAM.
- WiFi fit (DRAM with WiFi + BLE): xiao_esp32s3 73.9%, heltec V4/V43 75.0%, V4-R8 75.3%, lilygo_t3s3 74.5%, meshnology_w12 75.6%, station_g2 74.5%, thinknode_m9 74.7%. Over without trims: heltec V3 +60 KB, wireless tracker +62 KB, tracker V2 +80 KB, xiao C3 +74 KB, ttgo_lora32 +36 KB, xiao C6 +26 KB, tlora C6 +25 KB, T-Beam +3 KB.
- T1000-E (nRF52, BLE+USB): CLI golden 0/150 and protocol golden 0/133 vs the pre-S8 image on the same state.
- XIAO ESP32-S3 (WiFi build): DM/ACK both ways with the T1000-E over USB and over WiFi TCP; protocol golden 133/133 identical over TCP vs USB; USB and TCP clients at once: the message-waiting push reached both, either could fetch and command.
- Test tools: `mesh_test.Node` sends DEVICE_QUERY v3 (it missed v2-only nodes), takes `tcp:<host>[:port]` (also `cli.py`, `companion_proto_test.py`); `scope_test.py` uses a throwaway private channel (its Public-channel messages reached the architect's phone).

**BLE on air (USB BT dongle, a bench script: WinRT pairing with the passkey, then bleak; `ble:<MAC|name>` works in every bench tool):**
- T1000-E (nRF52): fresh pairing, bonded reconnects with encryption (CCC subscribe) 3/3, bond survives reboot, repeat pairing OK, 5/5 connect cycles; protocol golden 133/133 identical over BLE vs USB on the same state; 120-contact dump over BLE: all 120 once, end frame, 0.4 s; DM/ACK both ways with the XIAO (T1000-E over BLE, XIAO over WiFi).
- XIAO ESP32-S3 (WiFi build, WiFi joined): protocol golden 133/133 identical over BLE vs TCP; BLE + TCP clients at once: MSG_WAITING on both, fetch over BLE, 59-contact dump over BLE with TCP attached, commands answered on both; WiFi stayed connected throughout.
- One unexplained failure, not reproduced: the very first pairing of the T1000-E (on the superseded first S8 build) left a Windows-side bond the node did not hold (discovery hung, then encrypted connects dropped ~60 ms in). Every fresh pairing since, on the current image, bonded correctly. Watch first pairings on nRF companions.

**Open:**
- Idle cost of an enabled-but-unconfigured WiFi driver (power, BLE) on the 8 WiFi boards.
- The 8 boards that need contacts/offline-queue trims for WiFi (architect's call).
- nRF52 companion +0.7 KB RAM: the USB recv queue could be 2 deep.
- Native-Linux build warnings, pre-existing (unused USB ISR with no device, `byte` maybe-uninitialized, a vcontact sign-compare).
- STM32WL UART path and native-Linux TCP are build-verified only.

## 11. Memory and WiFi-cost measurements (2026-09-24, architect's questions)

**Idle WiFi cost on BLE** (XIAO S3, `ble_perf.py`: 100 command round trips, 3 × 59-contact dumps):

| State | Round trip mean / p95 | BLE dump throughput |
|---|---|---|
| WiFi compiled out | 267 / 319 ms | 391 contacts/s |
| WiFi compiled in, `wifi.enabled 0` | 258 / 336 ms | 358 contacts/s |
| WiFi joined | 284 / 380 ms | 109 contacts/s (architect: "still good") |

Round trip ~250 ms is the BLE connection interval + Windows (same on the T1000-E, no WiFi). An idle driver costs BLE nothing measurable; a joined link cuts BLE bulk throughput ~3x (coexistence time-sharing). Current draw cannot be measured on this bench (needs a USB power meter or a PPK2).

**Per-entry cost** (Heltec V3 overflow deltas): one contact 188 B (154 B since 2026-12-24, LLD 02 §40), one offline-queue slot 173 B. Network pool trim (NET_BUF 36→16, NET_PKT 14→8, contexts 6→4) saves 8.9 KB **but breaks TCP** (the node reset the connection mid contact dump); WiFi static RX buffers 10→4 save 0 B at link time (heap-allocated). No free WiFi-side trim.

**Runtime peaks with WiFi + BLE under load** (XIAO built to mimic a no-PSRAM board: WiFi heap and net buffers in internal RAM; `CONFIG_ZEPHCORE_MEM_STATS`, `get mem`, after BLE dumps, TCP protocol golden, DM/ACK, BLE + TCP together): system heap 80.6 KB, peak 69.4 KB (11 KB spare: tight). 18 thread stacks, 49.9 KB allocated, ~19.4 KB peak in total; e.g. `main` 8192/3508, `tcp_companion` 4096/1524, BT controller 4096/964, BT TX 4096/564, BT RX 4096/1492, sysworkq 4096/1572, `usbd` 1024/820, BT LW WQ 1408/1172. Only exercised paths are covered (not signing, keygen, GPS, imports).

**Largest DRAM symbols** (Heltec V3 companion, no WiFi): `companion_mesh` 119 KB (contacts + offline queue), system heap 45 KB, packet pool 8.3 KB, `z_main_stack` 8 KB, **`companion_acl` 5.1 KB — a ClientACL that CommonCLI's constructor requires and the companion never uses** (every companion, nRF52 too), BLE send/recv queues 4.3 KB each, BT stacks 4 KB each.

**Reclaim candidates (not implemented):** R1 drop `companion_acl` (CommonCLI takes the ACL by pointer, nullptr on the companion like the region map): −5.1 KB on every companion. R2 right-size stacks from measured peaks with margin (`main` 8→6 KB, `tcp_companion` 4→2.5 KB, BT TX / controller 4→2-2.5 KB) after a fuller load (signing, keygen, import): ~−7 KB. Heap: leave.

**Per board, WiFi on no-PSRAM** (overflow, then after R1+R2 ≈ 12 KB, then an example contacts/queue split):
- T-Beam: 3.1 KB → fits with R1 alone.
- XIAO C6 / T-LoRa C6: 25.7 / 25.2 KB → ~13.5 KB → −72 contacts (350→278) or −78 queue slots (256→178).
- Heltec V3: 60.5 KB → 48.3 KB → contacts 350→220 and queue 256→118.
- Wireless Tracker: 62.2 KB → 50 KB → contacts →215, queue →115.
- Wireless Tracker V2: 79.6 KB → 67.4 KB → contacts →180, queue →50.
- XIAO C3: 74.0 KB → 61.8 KB → contacts 300→150, queue 256→60.
- TTGO LoRa32 (classic ESP32): 35.9 KB with only 50 contacts + 32 queue slots (15 KB total) — cannot fit.

## 12. R1 + R2 (architect-approved 2026-09-24; offline-queue size stays, contacts decided later)

- **R1:** `CommonCLI` takes the `ClientACL` by pointer (`nullptr` on the companion, like the region map); `main_companion`'s never-used `companion_acl` (5128 B) is gone. `CommonCLI` stores `_acl` and, as upstream's, never reads it.
- **R2**, from a bench script peaks (fresh BLE pairing + bonded reconnects, protocol golden over BLE and TCP, 8 KB sign, key export/import, flood advert, 120 contacts added and dumped over BLE; T1000-E and a XIAO built to mimic a no-PSRAM board):
  - `MAIN_STACK_SIZE` per role in Kconfig: companion 6144 (peaks 3008 B nRF52, 3716 B ESP32-S3; the LoRa-E5 already ran 6144), servers 8192. Removed from `zephcore_common.conf`.
  - ESP32: `BT_TX_PROCESSOR_STACK_SIZE` 4096 → 2048 (peak 564, 724 on the re-run). `BT_RX_STACK_SIZE` stays 4096: its raise was for a phone pairing with a resolvable private address, not reproducible on the bench.
  - **Controller stack not trimmed (dropped from R2):** on S3/C3 the HAL hardcodes the controller thread to 4096 (`components/bt/controller/esp32c3/bt.c`, fallback `#define` of a Kconfig symbol that only exists for C2/C5/C6/H2); `ESP32_BT_CONTROLLER_STACK_SIZE` is only a lower-bound check there. Setting it to 3072 left DRAM byte-identical and the thread still at 4096. On classic ESP32 it is the real size, but that controller (BTDM) was never measured, so the setting stays at the default. First attempt also added a Kconfig warning on BT-off ESP32 builds (observer, uplink); gone with the revert.
    **Superseded 2026-10-06 (1.17.7):** the hal_espressif that came with Zephyr `74b7173e9c9` sizes the S3/C3
    controller thread from `ESP32_BT_CONTROLLER_STACK_SIZE` (default 4096, no longer hardcoded), and
    `boards/common/esp32c3s3_common.conf` now sets 2048. Measured on a XIAO ESP32-S3: peak 964 B at 2048 with BLE
    only, 1108 B with a Wi-Fi station link up (repeatable over 7 boots). Heltec V3 companion dram0 free 488 B ->
    2,536 B, Wireless Tracker 760 B -> 2,808 B. Not measured on C3 hardware or on the two Heltec boards themselves.
    Record: `westchanges/74b7173e9c9_2026-10-06.md`, the maintainer's notes.
  - `tcp_companion` listener 4096 → 3072 (peak 1524).
  - Heap unchanged (80.6 KB, peak 69.4 KB with WiFi + BLE: tight).
- **BLE reconnect after a fresh pairing (open, intermittent):** twice today a bonded reconnect shortly after a fresh pairing failed at the encrypted CCC write (link dropped ~60 ms in / "operation cancelled"), both soon after flashing a new image; 18/18 sessions in 6 later runs (a bench script) and every later `mem_load` pairing passed. The pre-slice-8 image cannot run the harness (its first BLE session never answered APP_START under the old arbitration), so whether it predates slice 8 is unknown. Watch first pairings on nRF companions; `ble_rebond_test.py` reproduces the sequence.
- **Verification (post8b + the controller revert):**
  - Build matrix: 10 role builds OK, warnings unchanged vs post8a. RAM: nRF companions −6976 B (wio 231264 → 224288, t1000e 223136 → 216160, rak plog 232736 → 225760), LoRa-E5 −4928 B, Heltec V3 companion −9032 B, XIAO release 271040 B DRAM (71.2%, was 73.9% before R1/R2); servers +192 B (the `CommonCLI` pointer path), observer/uplink unchanged.
  - `mem_load.py` with the new sizes: T1000-E main 3008/6144; XIAO (no-PSRAM mimic, WiFi joined) main 3828/6144, bt_tx_processor 724/2048, tcp_companion 1524/3072, heap peak 68.1 KB / 80.6 KB. No sentinel trips.
  - Release images: T1000-E CLI golden 0/150 vs slice 8 and protocol golden 0/133 apart from two contacts learned over the air; XIAO protocol golden 0/133 over USB, BLE and TCP; `ble_perf` with WiFi joined 129 contacts/s (was 109), latency mean 298 ms.
  - Three clients at once on the XIAO (USB + BLE + TCP): DEVICE_QUERY answered on each, three rounds; a contact dump requested over BLE reached all three (59/59/59, upstream broadcast semantics); all three still answering afterwards.

## 13. Wi-Fi flood wedge (found and fixed 2026-09-24)

Found while measuring heap margins for the contacts question (§11-12). **Every Wi-Fi companion stopped working over Wi-Fi after a burst of unicast traffic**: 200 frames/s (~2.2 Mbit/s) of UDP to a closed port for 30 s, which the node answers with ICMP port-unreachable. Afterwards it reported `connected` but answered neither ping nor TCP until reboot; BLE and USB were fine. Broadcast at the same rate, and unicast to the open DHCP port (68, dropped silently), did not trigger it, so the trigger is the node transmitting under load. Reproduced on the PSRAM release image (the 8 `wifi: true` boards) and on the no-PSRAM mimic. Not in any release (slice 8 is uncommitted). Three stacked bugs, each visible only once the previous one was fixed:

1. **RX livelock**, Zephyr `drivers/wifi/esp32/src/esp_wifi_drv.c`. The station/AP RX callback runs on the Wi-Fi task and waited up to 100 ms (`K_MSEC(100)`) for a net buffer. Under load: RX thread slowed by failing ICMP sends, RX data pool dry (all 36 buffers held by 4 queued packets), each frame then costs the Wi-Fi task 100 ms, the Wi-Fi heap fills with queued frames, TX allocation fails (`-ENOBUFS` on every send); the LAN's background traffic sustains it forever. Evidence: `net mem` RX DATA 0/36 free, heap 76 B free, `rx_q[0]` and `wifi` both pending with timeouts. Fix: `K_NO_WAIT` (drop the frame, as ESP-IDF's netif glue does). **Patch `patches/zephyr/0017-wifi-esp32-rx-never-block.patch`.** AMPDU TX (disabled as a test: same wedge) and the callback's return value (ESP_OK instead of -EIO: same crash) were ruled out.
2. **Heap corruption**, Zephyr `lib/heap/shared_multi_heap.c`. With the livelock gone the PSRAM image rebooted instead (release: reset-on-fatal; debug: `heap corruption (free list linkage)` then `double free?` at a PSRAM address, panic in the `wifi` thread). `sys_heap` is documented as not synchronized and `shared_multi_heap` added no lock, but hal_espressif's `esp_heap_adapter.h` routes every `CONFIG_ESP_WIFI_HEAP_SPIRAM` allocation through it from several threads. Fix: a `k_spinlock` around every pool operation, as `k_heap` does. **Patch `0018-shared-multi-heap-lock.patch`.** No-PSRAM builds use `k_malloc` (locked) and only had bug 1.
3. **PSRAM realloc**, hal_espressif `zephyr/port/include/esp_heap_adapter.h`: `os_wpa_realloc_func`/`esp_bt_realloc_func` freed the block and returned a fresh uninitialized one. Fixed upstream in hal_espressif `af97fb02df` (2026-09-23), after our pin. **Backported as `patches/modules/hal_espressif/0001-heap-adapter-psram-realloc.patch`** (new `hal_espressif` hook in `cmake/zephyr_patches.cmake`); delete it at the first west update whose hal pin contains `af97fb02df`.

Zephyr main (`15723416fdd`, fetched 2026-09-24) has none of the three and still pins hal_espressif `064142dfcd` (2026-09-18), so a main sync would not help; not synced.

**Verification (release XIAO, built from the patch files on a reset tree):** 200/300 frames/s floods and repeated ~10k frames/s blasts all recover (ping 3/3 within 10-15 s), no reboot (uptime delta = wall delta); protocol golden 0/133 over USB, BLE and TCP; USB + BLE + TCP clients at once. No-PSRAM mimic: same floods and blast recover, no reboot; its heap touched 80.4/80.6 KB under the blast and recovered. Build matrix (`post8c`): all 10 roles OK, RAM byte-identical to `post8b`, warnings unchanged except observer/uplink -1 each (the reverted controller-stack line, §12).

**Open (low):** one hard hang (console stopped mid-line, no fatal dump) on the debug image during the ~10k frames/s blast, with all three fixes in; not reproduced in 5 further blasts on the debug image with a ROM-printf timer probe, nor on the release image. That rate is far beyond real LAN traffic. If it recurs: the probe (a `k_timer` ISR calling `esp_rom_printf` with `k_current_get()`'s name every 2 s) tells interrupts-off from a spinning thread.

**PSRAM heap margin:** the internal system heap on PSRAM builds is 55 KB (Kconfig `ADD_SIZE` sum with the Wi-Fi heap in PSRAM) and `mem_load` peaks at 54.1 KB. Tight but, with bug 2 fixed, exhaustion is survivable. Raising it is cheap on these boards (DRAM 71-76%); not done, open for decision.

**2026-11-23:** the RX fix (item 1) is upstream as `30ccc940f63` (same `K_NO_WAIT` on the station and AP
callbacks, plus a rate-limited warning and a drop count in the Wi-Fi statistics), and patch `0017` is retired.

## 14. PSRAM heap raise + WiFi + BLE on four no-PSRAM boards (architect decision 2026-09-24)

Decision: raise the PSRAM heap, keep WiFi + BLE together, pay with contacts (offline queue stays 256). "Largest count that is viable and somewhat safe."

- **PSRAM heap:** `CONFIG_HEAP_MEM_POOL_SIZE=73728` in `wifi_companion.conf` (was the ADD_SIZE sum, ~55 KB; peak 54.1 KB under `mem_load`). Zephyr takes the larger of this and the sum, so no-PSRAM boards (sum ~81 KB) are unaffected. XIAO release DRAM 71.2% → 76.2%; the other PSRAM boards were 74-76% and gain the same ~18 KB.
- **No-PSRAM ESP32-S3 trims** (Kconfig defaults, `ZEPHCORE_COMPANION_WIFI && SOC_SERIES_ESP32S3 && !SOC_FAMILY_ESPRESSIF_SPIRAM`): `HEAP_MEM_POOL_IGNORE_MIN=y` so the 72 KB is the heap (was 81 KB), WiFi static RX 10 → 6, dynamic RX 32 → 16, dynamic TX 32 → 16. S3 only: C3/C6 (BT ADD 50 KB) and the classic ESP32 run other controllers, not measurable here, so they keep Espressif's reservation.
- **TCP queues:** new `ZEPHCORE_TCP_QUEUE_SIZE` (default 8; was the BLE depth, 24) for both TCP queues, −5.7 KB. The RX thread now waits up to 250 ms for queue room instead of dropping (socket not read meanwhile, so TCP flow control pushes back); `sock_mu` is not held there.
- **Boards and contacts** (`board.conf` `ZEPHCORE_MAX_CONTACTS`, `capabilities: wifi: true`), largest count that links with ≥2 KB DRAM spare at 188 B/contact:

  | Board | Contacts (was 350) | DRAM |
  |---|---|---|
  | heltec_wifi_lora32_v3 | 140 | 99.37% |
  | heltec_wireless_tracker | 130 | 99.32% |
  | lilygo_tlora_c6 | 280 | 99.20% |
  | xiao_esp32c6 | 280 | 99.31% |

  Not enabled: **heltec_wireless_tracker_v2** (would be ~40 contacts, not viable; its USB companion +14 KB), **xiao_esp32c3** (short even at 0 contacts), **ttgo_tbeam / ttgo_lora32** (classic ESP32: the WiFi driver is not even enabled in their devicetree and T-Beam's BLE already runs on a 2 KB heap margin; the earlier "T-Beam fits at 140" in §11 was a build without the WiFi driver).
- **Superseded 2026-12-25 (LLD 06 §35):** the default is 250, the C6 boards use it, and what does not fit is chosen instead of cut off.
- **Existing contacts beyond the new limit are lost on update:** `loadContacts` stops when the table is full (`ZephyrDataStore.cpp` `onContactLoaded` returns false), and the next save writes only what was loaded. Auto-add brings contacts back as their adverts are heard. Upstream's WiFi builds keep 350 because they are WiFi-only (no `BLE_PIN_CODE` in any `*_companion_radio_wifi` env).
- **Verification.** Bench stand-in for the V3: XIAO S3 built with `CONFIG_ESP_SPIRAM=n` (trims applied, 72 KB heap, TCP depth 8, 80 contacts because the XIAO also carries the USB companion; 99.0% DRAM). `mem_load`: all steps pass, heap peak 61.6/73.2 KB, main 3668/6144. Floods 200/300 frames/s and two ~10k frames/s blasts: all recover, no reboot, heap ran full (73.0/73.2 KB) under the blast and drained back to 56 KB. USB + BLE + TCP at once: 59/59/59 contacts dumped, TCP lossless at depth 8. TCP protocol golden: 1 difference, the reported max-contacts byte (0xaf = 350/2 → 0x28 = 80/2). The C6 boards are build-verified only (no hardware); their heap is Espressif's default reservation.

## Close-out note (2026-09-26): BLE reconnect after an update

The architect's field observation: MeshCore apps retry continuously, so after a node update the app reconnects on
the node's first advertisement. That is the window the two failures fell in, and `ble_rebond_test.py` does not
exercise it (it re-pairs). Init order checked: `settings_load()` runs before the first advertisement, so keys are
in RAM in time. New harness a bench script:
bond kept, reboot or reflash, session opened at once.

Result (T1000-E, 2026-09-26): **reflash 4/4 and reboot 6/6 pass** (reconnect ~8 s after a UF2 flash including the
bootloader, ~1.7 s after a reboot). An update does not drop the node's keys. What did reproduce the field symptom
exactly (connect OK, encrypted NUS CCC write fails "Unreachable", every retry) was a T1000-E whose **node-side bond
had been lost days earlier while Windows still held its half**: nRF52's BLE identity is the FICR address, so it
survives a settings/NVS wipe, the central presents an LTK the node no longer has, and Windows (like iOS) does not
re-pair on its own. The XIAO, bonded to the same PC, worked in the same minute. Any event that clears settings
without changing the address (role switch / format, the 1.16.2 bond move) produces it; the user must forget the
device on the phone. When this T1000-E lost its keys is not recoverable (production build, no log). A firmware-side
mitigation (e.g. detect "encryption failed, key missing" from a bonded-looking central and advertise a hint) would
be new work, not a bug fix.

## 15. USB CDC console truncation after the Zephyr bump (found and fixed 2026-09-27)

A `packet_logging.conf` repeater (RAK3401 1W) feeding mctomqtt produced RAW lines cut after ~64 bytes, RX lines
missing their start and a corrupted `get public.key` reply. Cause: Zephyr `6d69698de74` (merged 2026-09-25, in our
`3e7672a71bd` pin) moved `usbd_cdc_acm.c` TX from a ~1 KB ring to 64 B net_bufs. `cdc_acm_poll_out()` (the path of
`printk` and every `uart_poll_out`) only fills the current buffer and leaves rotating it to `tx_fifo_work`, which
cannot run while the writing thread is inside a burst, so everything past one buffer was discarded. A bigger
`tx-fifo-size` does not help (it sizes the pool, not the current buffer). **Patch
`patches/zephyr/0019-usb-cdc-acm-poll-out-flush.patch`:** on a full buffer, `poll_out` calls
`cdc_acm_tx_fifo_enqueue()` once (thread context only) and retries; it never blocks, and drops only when the pool
itself is empty. The USB threads (coop 8) outrank main, so buffers recycle during a burst. Bench: 3000 max-length
RAW+RX pairs back-to-back at ~111 KB/s, 0 lost; worst RF output is ~16 KB/s (SF7 BW500). No upstream issue found.
The console's second-writer problems found in the same work are in LLD 07b §9.1.

## 16. The USB session follows the bus; the contact dump needs a client (2026-10-06, 1.17.7)

Started from a bench drop-out that turned out to be host-side (the maintainer's notes):
the monitor's USB hub resets on a session unlock, and the node behaved. Reading the path it would have taken found two
things.

**A session could outlive its host.** A wired session starts on the first inbound traffic and ended on two messages
only: `USBD_MSG_CDC_ACM_CONTROL_LINE_STATE` with DTR low, and `USBD_MSG_VBUS_REMOVED`. A host that goes away any other
way sends neither: a hub reset upstream (VBUS can stay up, the old device instance and the handle on it are gone, and
Windows sends no DTR=0 to the re-enumerated device), or a PC that sleeps with the port open. The CDC class is no help:
it writes `line_state` only in the SET_CONTROL_LINE_STATE handler, so it reports the old DTR across a reset. Since
1.17.7:
- `USBD_MSG_RESET` is reported as a DTR drop, like VBUS loss (`host_gone()` in `ZephyrUSBCDC.cpp`). At enumeration no
  port is open and it does nothing.
- `USBD_MSG_SUSPEND` / `RESUME` / `RESET` fire a bus callback. `ZephyrCompanionUSB.cpp` keeps `usb_link_up` = session
  open and `!usbd_is_suspended()` (the stack's own state, read at each transition, so a stray or late message cannot
  leave it wrong), and tells main about each edge through `on_connected` / `on_disconnected`. A suspended session is
  therefore not a client: nothing is queued for it and it does not hold up the last-client cleanup. The session itself
  is kept, so pushes resume when the host wakes without the app having to send anything.
- The class does not restart TX on resume (patch 0019's note), so a resume edge kicks `uart_irq_tx_enable()`.
Why edges and not only a flag: main cancels the dump and the pending sync on the link-down event. A transport that
turned "not connected" without that event would leave the dump active with nobody to send it to (next item).
Not exercised on hardware: which of these messages a real hub reset or PC sleep delivers on nRF52 and ESP32-S3, and
whether Windows keeps a COM handle across a reset-resume (then the session restarts only on the app's next frame).

**The contact-dump loop could run with no client.** `run_contact_iteration()` looped `while (!isWriteBusy())`, and
`continueContactIteration()` returns true when its write failed (it retries the same contact later). With no client
connected nothing is busy and no write succeeds, so the loop never ended and main never reached the
`MESH_EVENT_LINK` that cancels the dump: no mesh handling until a client connected, which then received the rest of
the dump unasked. The last client can leave while main is inside the loop, because the transports' callbacks run on
threads that preempt it. Over USB that is not a narrow window: the host drains the ring faster than the pump fills
it, so main stays in the loop for the whole dump. Reproduced on a T1000-E with 350 contacts (dump ~70 ms on the node):
port closed at a random time within 0.3 s of `CMD_GET_CONTACTS`, 17 hits in 120 tries, every hit a close before 70 ms,
the dump resuming exactly where it stopped. With `companion_serial.isConnected()` added to the loop condition: 0 in
120, same seed. In since slice 8 (`38f815a`, shipped in 1.17.6).

**Left as it is (architect, 2026-10-06): one client can still hold up another.** `MultiSerialInterface::isWriteBusy()`
is any-busy and `writeFrame()` all-or-nothing (upstream's text), and `CompanionSerial` holds a reply any client
refused; while it is held no command is read, and each retry re-broadcasts it. A client that stays connected with a
full TX queue (a host app that keeps the port open and stops reading) stalls the others. Needs two clients; judged too
improbable in standard app use to rework the reply path. The design that would remove it, kept for the day it is
wanted: a reply is owed to the client that asked and the others get a copy if they have room; a client's next command
is not read while that client is busy (which makes the hold slot unnecessary); the dump is paced by, and cancelled
with, its requester; a push never takes the last slot a reply needs. Its cost is that bystander clients no longer get
every reply frame (§10 measured 59/59/59).

**Reversed 2026-12-05 (`3f076e11`): the reply is owed to the client that asked.** It happened on the maintainer's own
Wio Tracker L1: a bench script held the USB port open and read it once a minute while the phone synced over BLE. The
USB ring filled; each retry of the held reply reached the phone again (one Public message about 200 times), and while
it was held no command was read and every push was dropped. (The adverts missing from the app at the same time had
another cause: all 250 contacts were favourites, so no new contact could be added.) Now: `MultiSerialInterface` remembers the
interface the last command was read from (`lastSource()`, fenced); `CompanionSerial` sends a reply (< 0x80) to that
client and a copy to every other connected client only where it fits, never held or retried for them; a reply the
asking client refuses is held for it alone, retried to it alone, and dropped once it is gone; while it is held,
nothing else is written and no command is read, as before; `isWriteBusy()` is the asking client's, so the contact
dump is paced by it (by all clients once it is gone). Pushes unchanged (every client, lossy). What the recorded design
had that this leaves out: per-client command gating (a client that sends a command and then never reads its reply
still holds up the others until it disconnects) and the push/last-slot rule. Cost as foreseen: a bystander that is
slower than the asking client misses frames of the other's contact dump. UNIT-CSER-001..003 (each fails on the
old code); 309/309. Flash +160 B on the T1000-E, RAM unchanged; built T1000-E, XIAO S3, Wio Tracker L1, RAK4631.
Bench, one client (USB) on T1000-E and XIAO S3: contact dump complete with no repeat before and after, 5 bursts of 4
pipelined CLI commands answered 20/20, DMs both ways. Not run on hardware: two clients at once (the PC had no
Bluetooth adapter, the XIAO no WiFi network). Seen in passing: `USB_RECV_QUEUE_DEPTH` is 4, so a host that pipelines
more than four commands loses the rest at input (`usb_rx: recv queue full`), unchanged.
2026-12-07: rewritten on `dev` (same behaviour, tests UNIT-CSER-001..003 rewritten).

## 17. Design notes (moved out of code comments, 2026-10-06)

**Backend selection (`ZephyrCompanionUSB.cpp`).** The byte transport is normally a native-USB CDC-ACM UART, but the
same frame parser, TX ring and CLI run over a plain UART, for boards whose USB-C is a USB-UART bridge (Heltec V3,
CP2102) or that have no USB device controller. A board selects it with the `zephcore,companion-uart` chosen node;
without one the sole `zephyr,cdc-acm-uart` is used, so native-USB and nRF builds resolve as before. A plain UART has
no DTR, so a session there lasts until reboot. The `cdc_acm_uart` DT node can exist without the class driver compiled
(`esp32s3_usb_otg.dtsi` exposes it unconditionally; the class comes with `esp32s3_usb.conf`); `COMPANION_HAS_BACKEND`
folds that in so `DEVICE_DT_GET` never names an undefined ordinal, e.g. on a debug ESP32-S3 companion.

**Partial-input timeout.** A frame or text line left unfinished for `USB_FRAME_TIMEOUT_MS` resets the parser. The
timestamp is refreshed on every text byte, so in text mode it is an inactivity limit: a stray printable byte falls
back to IDLE (a later binary frame parses) without cutting a line that is being typed. It is checked only when bytes
arrive; it is not a timer and wakes nothing.

**Detach before a reset (`zephcore_usbd_detach()`).** `usbd_disable()` -> `udc_disable()` drops the D+ pull-up, the
only thing that makes the host see an unplug. A soft reset does not: on the ESP32-S3 `esp_restart_noos()` resets
WiFi/BT, timers, SPI, UART, DMA and crypto but nothing USB, so the PHY pad stays enabled and the host keeps talking
to an endpoint the firmware has abandoned (this is the OTG controller). The same reasoning was once applied to the
USB-Serial-JTAG console for GH #43 and reversed on 2026-11-30: `reboot()` no longer touches the USJ pad, see LLD 10
§Board. It is safe from the usbd message callback because `CONFIG_USBD_MSG_DEFERRED_MODE` is on by default: the
callback runs on the system work queue, not in the device stack's context, so `usbd_disable()` is not re-entered from
the thread it stops.

**Companion transports (`main_companion.cpp`).** As upstream's `companion_radio/main.cpp`: every transport the build
has is a `BaseSerialInterface` in one `MultiSerialInterface`; `CompanionMesh` sees only that, through
`CompanionSerial`. A command from any of them is served; its reply is owed to that client and copied to the others
where it fits (§16, reversed 2026-12-05). The dump advances as far as the asking client has room: BLE and TCP below
their 2/3 high-water mark and not congested, USB with room for a whole frame; a transport's TX idle brings the pump
back.

## 18. Design notes (moved out of code comments, whole tree, 2026-10-06)

### `adapters/ble/ZephyrBLE.cpp`

**`adv_running` is the ground truth for "the controller is advertising".** Set when `bt_le_adv_start()` returns
success. Cleared when `bt_le_adv_stop()` is called explicitly (`set_enabled(false)`, the interval change in
`adv_slow_work`, the restart in `update_name`), and when a phone connects: Zephyr stops advertising by itself then,
because the connection takes the single `BT_MAX_CONN=1` slot, and it is set again when `recycled()` -> `start_adv()`
runs. It is exposed as `zephcore_ble_is_advertising()` for the companion's advertising watchdog (the housekeeping
pass in `main_companion.cpp`), which catches transient `bt_le_adv_start` failures. Arduino's nRF52 code has an
equivalent 10 s watchdog (`SerialBLEInterface.cpp`).

**The NUS service needs an authenticated link**, matching Arduino's `SECMODE_ENC_WITH_MITM` on bleuart. When the phone
tries to subscribe (CCC write) or send (RX write), Zephyr answers `ATT_ERR_AUTHENTICATION`; the phone's stack then
starts pairing (the PIN dialog), `security_changed()` fires at L3 or above, and the phone retries.

**Security is never requested by the node (ADR 0004).** Apple's Accessory Design Guidelines, §55: an accessory should
not request pairing until an ATT request has been rejected with Insufficient Authentication. Pairing therefore starts
when the phone touches an AUTHEN attribute. Bonded reconnects are encrypted by the stack from the stored keys
(`CONFIG_BT_SMP`, `CONFIG_BT_BONDABLE`).

**Unpaired connections are dropped after 15 s (`BLE_SECURITY_TIMEOUT_MS`).** A connection that never reaches security
L2 holds the node's only peripheral slot. With `CONFIG_BT_MAX_CONN=1` Zephyr stops advertising while the slot is
taken, and the advertising watchdog deliberately skips any state in which a connection exists, so a client that
connects and never pairs makes the node invisible to everyone else until a power cycle. A BLE scanner app left
connected does it by accident; iOS does it routinely. Nothing else times it out, because pairing is reactive by
design. The drop costs a legitimate client nothing: every characteristic on both services is `*_AUTHEN`, so an
unsecured connection cannot read, write or subscribe. The window has to cover discovery plus the phone's own pairing
dialog; 15 s matches upstream MeshCore PR #3263, which measured a real unpaired connection dropped at about 13 s.

**The advertised name is reduced to printable ASCII**, compacting in place: `:` and `;` become `-` (Apple's
guidelines), and non-ASCII bytes are dropped, because iOS's scanner blanks the whole advertised name if it contains
any non-ASCII byte (an emoji in the node name) and shows the device nameless. Only the BLE/GAP copy is changed; the
mesh node name is untouched and is still what the app shows.

**TX is event-driven**, like Arduino's HVN_TX_COMPLETE: `bt_gatt_notify_cb()`'s callback chains the next frame, and a
re-entrancy guard prevents concurrent notify calls. Nothing is sent before `ble_tx_ready`, which `security_changed()`
sets once the link is encrypted; sending earlier produces "No ATT channel for MTU" errors.

### `adapters/ble/ble_dfu.cpp`

**The legacy Nordic/Adafruit buttonless DFU service** mirrors Adafruit's `BLEDfu` (Arduino MeshCore >= 1.15.0), so the
same DFU tools work: a paired phone writes 0x01 to the control point and the device resets into the bootloader's BLE
OTA mode. The unbonded OTA reset is used (GPREGRET 0xA8, the same as `start ota`): the bootloader comes up as a fresh
DFU target and the tool scans for it again. Adafruit's 0xB1 bonded-resume path needs SoftDevice peer-data enrolment
that cannot be reproduced on Zephyr.

The service exposes the full legacy shape, not only the control point. iOS's `LegacyDFUService` treats the DFU Packet
characteristic (1532) as required, and discovery fails without it (the DFU "fails instantly"); it reads the DFU
Revision (1534 = 0x0001, "app mode") to classify the device as an application that supports the buttonless jump, and
without it the app cannot identify the device and shows it nameless. Packet is a no-op here, since the image upload
happens in the bootloader. All three characteristics are behind AUTHEN, matching the Arduino companion's service-wide
MITM floor; a bonded phone's DFU app reuses the OS-level bond and an unpaired stranger is rejected.

The service symbol is named `secure_nus_svc_dfu` for a reason. Zephyr registers static GATT services in the order the
linker's SORT_BY_NAME emits them, i.e. alphabetically by the symbol given to `BT_GATT_SERVICE_DEFINE`. This service
must sort after `secure_nus_svc` so the NUS attribute handles stay fixed; otherwise every NUS handle shifts and bonded
phones with cached handles get ATT 0x03 (Write Not Permitted) on the NUS RX write. A string sorts before its own
extensions, so NUS keeps the low range.

## 19. USB CDC: hang on the first reply after boot (2026-10-03, patch 0019, 1.17.7)

§15 covers the `poll_out()` half of patch 0019 (console bursts cut at 64 bytes). This is the `fifo_fill()` half,
found on a Wio Tracker L1 debug companion that went silent on USB whenever the host's first action after boot was a
CLI frame, with BLE still advertising.

Zephyr's net_buf rewrite of CDC ACM (`6d69698de74`) writes TX data into one `current` 64-byte buffer and leaves
handing a full one to the USB stack to `tx_fifo_work`. `cdc_acm_tx_fifo_space_get()` counts the free pool buffers
once the echo mitigation is done, but `cdc_acm_fifo_fill()` only enqueues a buffer after writing into it. With
`current` already full on entry it accepted 0 bytes while `irq_tx_ready()` reported space. `usb_uart_isr()`
(`ZephyrCompanionUSB.cpp`, which loops while `uart_irq_is_pending()`, as the Zephyr samples do) then never returned;
it runs on the system work queue that would run `tx_fifo_work`, so nothing flushed the buffer and every thread below
the work queue starved: main and logging dead, USB silent. `current` is full on entry when `poll_out()` filled it
(boot log, banner) or when it was filled before the echo mitigation, whose flush is scheduled
`CONFIG_USBD_CDC_ACM_TX_DELAY_MS` (100 ms) after the host opens the port.

Fix, in the driver at the architect's request (no guard in our ISR): `fifo_fill()` hands a full `current` to the
stack once and retries. Hung 3 of 3 boots before; 6 of 6 debug and 3 of 3 production boots answer after, and
`companion_proto_test.py` (133 steps) matches release 1.17.6 apart from the two build-date strings. A production image
was 3 bytes from the same state (the boot banner fills about 61 of the 64 bytes).

The same defect has a second state: while the class is suspended (the host asleep with the port open)
`cdc_acm_tx_fifo_enqueue()` does nothing, but space was still reported. Patch 0019 reports only `current`'s tailroom
while suspended. That part comes from reading the code and has not been run on hardware; §16 (the session leaves the
client list while suspended) covers the same host state from our side. Not reported upstream.

## 20. TLS: the broker's certificate chain has to be parseable (2026-10-10, 1.17.7)

Found on the architect's XIAO ESP32-S3 observer: WiFi connected, MQTT never. Host, port, TLS flag and user were
right, and the broker (port 8883) accepted `ECDHE-ECDSA-AES128-GCM-SHA256`, one of the two suites the
firmware offers.

Cause: the publisher does not verify the certificate (`TLS_PEER_VERIFY_NONE`), but mbedTLS still parses the chain
the server sends, and a chain it cannot parse fails the handshake. The two ciphersuite options in `observer.conf`
and `repeater_uplink.conf` pull in P-256 and SHA-256 only (`PSA_WANT_ECC_SECP_R1_256`, `PSA_WANT_ALG_SHA_256`).
The broker had renewed on 2026-10-07 with Let's Encrypt's "YE1" intermediate: a P-256 leaf signed
ecdsa-with-SHA384, under P-384 intermediates (four certificates, 3.4 KB, inside the 4 KB content length).

Fix: `CONFIG_PSA_WANT_ALG_SHA_384=y` and `CONFIG_PSA_WANT_ECC_SECP_R1_384=y` in both confs. Cost on the XIAO
observer: 5,072 B of flash, 8 B of DRAM. That covers Let's Encrypt's ECDSA chains and the SHA-384 RSA chains other
public CAs issue. Not added: SHA-512 and P-521, which public server chains do not use.

Proof, same source and the same settings on the node, flashed back to back without erasing: without the two
options MQTT stays disconnected (checked 70 s after boot); with them it connects. The node's own error code was
not read: release builds have no TLS logging.

Open: whether a P-384 chain ever worked. Let's Encrypt's earlier ECDSA intermediates (E5 to E8) are P-384 as
well, so the gap may date from the move to Zephyr main, where the mbedTLS feature set follows `PSA_WANT_*`
strictly, rather than from the broker's renewal. A plain RSA chain does work (test.mosquitto.org, LLD 13 §12).
The bench broker of LLD 13 could never have shown this.

## 21. `ZephyrUartStream`: an Arduino `Stream` over an IRQ-driven UART (2026-10-15, PR #109)

`adapters/transport/ZephyrUartStream.{h,cpp}`, for upstream code that talks to `Serial` (the KISS modem, LLD 07
§17). The device is the chosen `zephcore,kiss-uart` node, else the CDC-ACM UART where the board has the class
driver, else `zephyr,console`; the role's conf turns `UART_CONSOLE` and `SHELL` off so nothing else writes to the
port, and `main_kiss_modem.cpp` fails the build if the console driver is on and is the KISS port (`LOG_BACKEND_UART` depends on
`UART_CONSOLE`, so `debug.conf` cannot reach it either).

- **RX:** the ISR fills a 512-byte ring (single producer, single consumer). A full ring disables the RX interrupt
  and sets `_rx_paused`; `read()` re-enables it once it has taken a byte, so the host is held off by the UART or USB
  flow control instead of losing bytes. Every RX interrupt posts the role's `CLI_RX` bit. After pausing, the ISR
  leaves its loop (since 2026-12-21, §29): on the ESP32 USB Serial/JTAG `irq_rx_ready()` stays true with RX off.
- **TX:** `write()` puts what fits into a 1024-byte ring under a spinlock and enables the TX interrupt; the ISR
  fills the FIFO from it under the same lock and disables the interrupt inside the lock when the ring is empty,
  so a concurrent `write()` cannot lose its enable. Draining posts `HOST_TX_IDLE` and gives `_tx_drained`.
  `availableForWrite()` is the free space, which upstream's `tryFlushFrames()` writes chunks against
  (`Print::availableForWrite()` was added to `helpers/compat/Stream.h` for it, default 0).
- **flush():** waits on `_tx_drained` for at most 200 ms (used before the KISS reboot reply).
- With no host reading (CDC port closed, USB-Serial-JTAG unattached) the TX ring fills and stays full; the modem
  then stops draining radio packets until the host reads. Upstream behaves the same.
- Not reused from `ZephyrCompanionUSB`: that one is the companion's framed transport (frame parser, BLE
  arbitration), not a byte `Stream`.

## 22. TCP companion: a client that stops reading froze the node (2026-10-20, 1.18.1)

Reported as XIAO ESP32-S3 WiFi companions on 1.17.7/1.18.0 that "froze, no TCP until a cold start" (Kimotu, HA over
TCP) and reproduced on the bench (the maintainer's notes). A client that connects, asks for
data (APP_START, GET_CONTACTS) and then stops reading blocks the companion main loop: on a release 1.18.0 build the USB
CLI did not answer for more than 30 s per stalled connection, then the node recovered when the connection ended. A
client that stays connected without reading keeps it blocked. With the scratch watchdog (30 s) every such block ended in
a watchdog reboot within 1-3 attempts; without it the node did not reboot in 18 attempts.

**Evidence.** A scratch watchdog fed from the companion main loop recorded the hang: `main` pended on `sock_mu`; its
owner was the system workqueue in `tx_drain_work_fn`, parked in the `k_poll()` of `send_check_and_wait()`
(`subsys/net/lib/sockets/sockets_inet.c`), waiting for TCP window space. The current hold was only 68 ms: the drain
re-took `sock_mu` frame after frame while the main loop, which took the same mutex in `tcp_link_up()` on every TCP
send, never completed an iteration.

**Cause.**
- `CONFIG_NET_CONTEXT_SNDTIMEO` was off, so the transport's `zsock_setsockopt(SO_SNDTIMEO, 2 s)` failed and the
  `(void)` cast hid it. Every send waited `K_FOREVER`, cut only by `CONFIG_NET_SOCKET_MAX_SEND_WAIT` (10 s) per attempt.
  The 2 s bound the code was written around never existed.
- `sock_mu` was held across those sends, and the main loop needed it for a link check.
- Found on the way: Zephyr's `zsock_shutdown()` implements only `SHUT_RD` for TCP; `SHUT_WR`/`SHUT_RDWR` return
  `ENOTSUP`. `tcp_companion_set_enabled(false)` used `SHUT_RDWR`, so disabling the transport never dropped a client
  (no runtime caller disables it today; `MultiSerialInterface::disable()` is unused on the companion).
- Zephyr main (checked 2026-10-19, `f78c4deb452`) is unchanged on all three points: a Zephyr bump does not fix it.

**Fix in 1.18.1 (2026-10-22): the Kconfig line only.** `ZEPHCORE_TRANSPORT_TCP` selects `NET_CONTEXT_SNDTIMEO`, so
the existing `SO_SNDTIMEO` call takes effect: a send that cannot complete in 2 s returns `EAGAIN`, and
`tx_drain_work_fn` already closes the client on that ("tx send timeout (peer not reading), closing client"). The
transport code is unchanged. What stays: `sock_mu` is still held across a send, so the main loop can still wait up to
~2 s per stuck send attempt (no longer unbounded); `SO_SNDTIMEO`'s result is still not checked (it cannot fail with
the option built in); a peer that accepts a few bytes per 2 s window can still stretch one frame; and the
`SHUT_RDWR` finding above is not fixed (no runtime caller).
The wait of the main loop ended on 2026-12-24 (section 31).

Verified on the XIAO ESP32-S3 (2026-10-20, scratch build with only this option turned on): 40 of 40 stalled-reader
cycles (`stallclient.py`) with no hang, the node closes the stalled client itself. Repeated on the dev tree's own
1.18.1 build (2026-10-22): 25 of 25 cycles with no hang (24 closed by the node, 1 still open after the 3 s drain
window, the next connect accepted), the USB CLI answered all 127 polls during the run, slowest 2.44 s (unbounded
before, more than 30 s). The MeshCore Windows app (v1.50.0) then connected over WiFi and synced contacts and channels.

**No reboot from the stall.** None of ZephCore's deliberate `sys_reboot()` calls is reachable from it, and the BT host
does not run on the system workqueue in this build, so a stall does not turn into a fatal error by itself.

**Not explained by this.** The "Restarted: SOFTWARE" reports (a fatal error, not a hang), including Innocent Killer's,
whose node has no TCP client.

## 23. BLE OTA for ESP32 companions (MCUmgr SMP, 2026-10-26, 1.18.1; ADR 0011)

**Why.** `start ota` on an ESP companion replied "OK - rebooting to BLE OTA DFU" and did nothing: WiFi OTA is
repeater-only (Kconfig `depends on ZEPHCORE_ROLE_REPEATER`), so the CLI fell into the nRF52 branch, and
`ZephyrBoard::startOTAUpdate()` only works with `NRF52_GPREGRET` (its error went into a throwaway buffer). WiFi
OTA on a companion costs ~107 KB DRAM. MCUmgr over BLE costs ~7.5 KB.

**Shape.**
- `boards/common/ble_ota.conf`, auto-included by `CMakeLists.txt` for `companion` + `SYSBUILD` + not classic
  ESP32 + not `ble_ota: false` in the board's `zephcore.yml` (read by `cmake/zephcore_board.cmake` into
  `ZEPHCORE_BOARD_NO_BLE_OTA`). Sysbuild always means MCUboot here (`sysbuild.conf`). Plain simple-boot builds
  have no slot 1 and get nothing.
- `MCUMGR_TRANSPORT_BT_DYNAMIC_SVC_REGISTRATION` (+ `BT_GATT_DYNAMIC_DB`): MCUmgr registers the SMP service at
  init; `ble_ota_init()`, called before `bt_enable()`, unregisters it, so the GATT table at boot (and its hash)
  is the same as without BLE OTA and no bonded phone's cached handles move. Unregistering before the stack is up
  is allowed (no work is submitted before `GATT_INITIALIZED`).
- `start ota` / the UI entry → `ble_ota_start()`: register, arm `CONFIG_ZEPHCORE_BLE_OTA_WINDOW_S` (600 s).
  `stop ota` or the timeout → unregister. Opening or closing the window changes the GATT database: the stack
  sends Service Changed to a connected peer and stores it for disconnected bonded peers.
- `MCUMGR_TRANSPORT_BT_PERM_RW_AUTHEN`: the characteristic and its CCC need an authenticated link (MITM passkey
  bond). The node still never requests security itself (ADR 0004): the client's access to the characteristic
  starts pairing. The upload-check hook (`MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK`) refuses chunks while the window is
  closed and keeps at least 60 s of window ahead while chunks arrive.
- The OS reset hook calls `zephcore_persist_before_off()`: MCUmgr's reset calls `sys_reboot()` directly, and
  lazily-deferred contacts/channels must reach flash first. It runs on the SMP work queue; the helper hands the
  flush to the main thread and waits, bounded.
- `ble_ota_init()` confirms the running image (`boot_write_img_confirmed()`) at every boot. With MCUboot in
  overwrite-only mode nothing reverts, so this only keeps the image state tidy for clients that list it.
- `MCUMGR_GRP_OS_MCUMGR_PARAMS`: clients (nRF Connect Device Manager) read buffer size and count and size their
  chunks and pipelining from it.

**Payload.** The signed app, which `build.sh` already ships as `<board>-update.bin` (the same file as the
configurator's flash-update and WiFi OTA). Never the `-merged.bin` (MCUboot at offset 0, not an app image).
nRF Connect Device Manager takes the `.bin`, or an NCS-style `.zip` (`manifest.json` with one `application` file
entry, `image_index` "0", plus the bin). Mode "Confirm only": overwrite-only MCUboot has no test/revert.

**Bench (XIAO ESP32-S3, 2026-10-26).**
- Window closed: service absent. Window open: an unbonded client is refused at the CCC write ("Insufficient
  Encryption"). Bonded: upload, mark permanent, SMP reset → MCUboot copies, the new image runs; identity, name,
  radio and TX settings kept. Done twice from the PC and once from the architect's iPhone (Device Manager, zip).
- `start ota`/`stop ota` repeated: register/unregister clean. Final tree build re-checked the same way.

**Speed.** iPhone, Device Manager, 4 buffers, receiver with 2475-byte buffers: ~24 KB/s, the 940 KB image in
~40 s (nRF companion images are 390-480 KB, so the same 20-40 s needs twice the rate on ESP). The bench PC's
Realtek USB dongle: 2.2-2.7 KB/s whatever the chunk size (900/2300 B) or pipelining (1/3 in flight): echo RTT
90 ms, about one 244-byte ATT packet per ~45 ms connection event. The node asks for 251-byte DLE but not 2M PHY
(`BT_AUTO_PHY_PERIPHERAL_NONE`; phones request 2M themselves), and connection parameters are deliberately left
alone (they are requested only after the app's sync, which an SMP client never does). The shipped conf uses
1 KB buffers; the phone rate with 1 KB buffers is not measured (architect, 2026-10-26: 1 KB stays, no
measurement needed).

**Traps found.**
- Without `IMG_ERASE_PROGRESSIVELY`, img_mgmt's first chunk checks whether slot 1 is blank by reading the whole
  slot (3.8 MB) in 64-byte reads. MCUboot erases slot 1 after every copy, so every second update stalled more
  than 60 s on the first chunk (a client timeout). Progressive erase: first chunk 0.2-0.4 s.
- img_mgmt resumes an upload whose `sha` it has seen: repeated partial uploads for speed samples need a fresh
  `sha` each time or they "finish" instantly.
- `MCUBOOT_BOOTLOADER_MODE_HAS_NO_DOWNGRADE=y` appears in the app's config but nothing reads it; equal versions
  (all images are 0.0.0) upload and boot.
- iOS has no manual bond: nRF Connect for Mobile connects, touches nothing protected, and the node's 15 s
  unpaired-connection timeout drops it. Subscribing to NUS TX, or Device Manager's own SMP access, brings up the
  PIN prompt.

**Cost and boards.** Against a plain sysbuild companion on the XIAO S3: DRAM +7.5 KB (net_buf pool 4 x 1 KB,
2 KB SMP work-queue stack, img_mgmt context, GATT attributes), flash +14 KB code (the `.bin` grew 544 B: the code
landed in existing segment padding). 2475-byte buffers: DRAM +13.4 KB. All 13 sysbuild ESP release companions
built with it on 2026-10-26: nine link (Heltec V4 78.6%, V4.3 78.7%, V4 R8 77.8%, Wireless Tracker V2 95.1%,
T3S3 77.0%, W12 78.2%, Station G2 78.1%, XIAO C3 91.6%, XIAO S3 77.3% DRAM). The four no-PSRAM WiFi companions
overflow (Heltec V3 5,680 B, Wireless Tracker 5,344 B, T-Lora C6 5,728 B, XIAO C6 6,256 B): they already run at
the largest contact count that links (ADR 0009). Halving the buffers saves only 2 KB. Architect's decision:
`ble_ota: false` on those four, contacts kept. Controls built without BLE OTA and without new Kconfig warnings:
classic T-Beam companion, simple-boot XIAO S3, Heltec V3 repeater (keeps WiFi OTA), Wio and RAK companions.

**Other `start ota` paths, same change.** A build with no OTA path (classic ESP32, simple-boot ESP builds,
nRF54L, MG24, STM32WL, native Linux) now answers `Err: no OTA in this build - flash over USB` and schedules no
reboot. The button UI's DFU page and the joystick UI's DFU item open the BLE OTA window on BLE OTA builds and are
hidden (button UI) or answer "No OTA in this build" (joystick) where there is no OTA path (LLD 11 §21).

**Not covered.** The 1 KB-buffer phone rate; Android; the UI entry on hardware (the bench XIAO has no display);
an upload interrupted by a disconnect and resumed (img_mgmt supports it, not exercised).

## 24. ESP32 BLE: controller-to-host ACL flow control off on S3/C3 (2026-11-08, Zephyr pin `f2c2b38702d`)

Zephyr `6822f5c87ad` (`drivers/bluetooth/hci/Kconfig.esp32`) defaults `BT_HCI_ACL_FLOW_CONTROL=y` on every Espressif
BLE build. Without it the controller forwards ACL packets whether or not the host has a free RX buffer, and the
ESP32 HCI driver drops what does not fit; upstream's case is a peripheral whose GATT write callback erases flash,
which stalls the host long enough to break L2CAP recombination. With it, the host reports its buffer count (Host
Buffer Size / Host Number of Completed Packets) and the controller holds data back instead.

The cost is memory. The host replaces the shared `hci_rx_pool` (16 ACL-size buffers at our settings) with an
`acl_in_pool` of 15 ACL-size buffers, a separate `evt_pool` of `BT_BUF_EVT_RX_COUNT` (14) 68-byte buffers, and 14
extra HCI command buffers. On the ESP32-S3 that is 2,600 B of dram0: the Heltec V3 companion overflowed by 640 B,
and the Wireless Tracker companion would have too. `boards/common/esp32c3s3_common.conf` sets it back to `n` for
every S3 and C3 board, which is the configuration all ZephCore ESP32 releases have shipped with. Classic ESP32 and
C6 boards kept upstream's default, which was on at that pin.

**2026-11-11 (Zephyr pin `3a7ed4fcd55`): off on every ESP32 board.** Upstream `3f5d4c43bcb` found that the Espressif
controllers reject Host Buffer Size when the host's ACL length is below 251 or 255 octets, depending on the SoC (the
blob does not say which), so `bt_enable()` failed with flow control on. It now defaults flow control on only when
`BT_BUF_ACL_RX_SIZE >= 255` (and defaults that size to 255 when nothing sets it). We set 251
(`zephcore_common.conf`, the L2CAP MTU of 247 plus the 4-byte header), so the classic ESP32 and C6 companions lose
flow control at this pin and get the 2.6 KB back; on S3/C3 the explicit `n` is now redundant with the default and is
kept as the record of the DRAM decision. Raising the RX size to 255 to switch it back on costs 4 B for every ACL RX
buffer on top of the pools above. The C6 had no room for it either: the `xiao_esp32c6` companion overflowed sram0 by
640 B at the 2026-11-08 pin with flow control on, and has 1,776 B free with it off. Whether the classic ESP32
controller is a "255" part, so that BLE did not come up on those companions at the 2026-11-08 pin, is open for the
bench (`westchanges/3a7ed4fcd55_2026-11-11.md`).

Our BLE RX path does not block the host: received frames are copied into the companion transport's queue in the
GATT write callback and handled on the main thread, and flash writes happen there. So the drop case upstream fixed
needs a host stall we do not create. Keep the option in mind as the fix if a phone sync ever shows lost or
corrupted frames from phone to node on ESP32 under load: switching it on needs about 2.6 KB of dram0 found elsewhere
first on the no-PSRAM boards (contacts are 154 B each, `ZEPHCORE_MAX_CONTACTS`), or `BT_BUF_EVT_RX_COUNT` lowered
together with `BT_BUF_ACL_TX_COUNT` (the first must exceed the second, `esp32_common.conf`).

## 25. Custom advertised name (2026-11-15, upstream #3754)

`zephcore_ble_set_custom_name()` (before `bt_enable()`) sets a name that `build_device_name_and_adv()` advertises
instead of `ZEPHCORE_BLE_NAME_PREFIX` ("MeshCore-") + node name, and as the GATT device name. The sanitising moved into
`sanitize_device_name()` and applies to both; a custom name that sanitises to nothing falls back to the default.
Set from `prefs.ble_name` at boot only (`set ble.name`, reboot to apply). Commands and prefs: LLD 06 §23.

## 26. Wi-Fi station: the driver owns reconnection (2026-11-23, Zephyr pin `7f9eaeaab7a`)

Upstream `d6a398a9b24` turns `CONFIG_ESP32_WIFI_STA_RECONNECT` on by default, and `2625223813a` reworked what it
does: when an established link is lost the driver raises `NET_EVENT_WIFI_DISCONNECT_RESULT`, enters its connecting
state and retries with hostap's backoff (short delays, then growing ones after three failures) until it connects or
the application disconnects; the recovery is reported as a normal connect result (after DHCP with
`WIFI_STA_AUTO_DHCPV4`). While the driver is connecting or connected, a `NET_REQUEST_WIFI_CONNECT` is refused with
`-EALREADY` and a synthetic `CONN_FAIL` connect result.

`ZephyrWiFiStation.c` used to reconnect on its own: `DISCONNECT_RESULT` scheduled a connect 5 s later, and every
failed connect result scheduled another 10 s later. With the driver reconnecting too, the first of those requests
landed on a connecting driver and got the refusal plus `CONN_FAIL`, which our handler answered with the next request
10 s later, and so on for as long as the link stayed up: one refused request and one spurious connect result every
10 s after the first drop, on the observer, the repeater uplink and the Wi-Fi companion. Not seen on hardware; found
reading the driver at this pin.

Fix (architect's choice, of: turning the driver's reconnect off, letting it own reconnection, or leaving it): the
driver owns it. `DISCONNECT_RESULT` now only clears the link state. The station still issues the first connect at
start and retries a failed attempt (a request without a timeout gets three short driver retries, then our 10 s);
`zc_wifi_station_reconnect()` (new credentials) still disconnects and connects. A connect that reaches the driver
while its disconnect is still in progress gets `-EBUSY` and is retried 10 s later, so a credential change can take
up to 10 s longer than before. Bench item: pull the access point's power for a minute with an observer or uplink
running; the node reconnects and MQTT resumes without a reboot, with no repeating "WiFi connect failed" lines.

## 27. Network work on the system work queue, no TCP SACK (2026-11-30, Zephyr pin `add26c03d61`)

**Cause.** Upstream `4f9f49ea2dd` turned `CONFIG_NET_DEDICATED_WORKQUEUE` on by default for the native stack (a
1280 B thread for the stack's timers, DHCP, DNS and interface work, which had run on the system work queue), and
`f50da8ed946` / `1d7ccf97852` made TCP SACK default on (receive reporting and send-side scoreboard). On the
no-PSRAM Wi-Fi companions that is +1,940 B of DRAM (`net_core.c` +1,464, `tcp.c` +428, `net_mgmt.c` +48), and the
Heltec V3 companion (overflow 952 B), Wireless Tracker companion (712 B) and XIAO C6 companion (sram0, 1,792 B) no
longer linked. The SX126x driver rebase in the same bump was -128 B.

**Fix.** `CONFIG_NET_DEDICATED_WORKQUEUE=n` and `CONFIG_NET_TCP_SACK=n` in the four fragments that turn on the native
stack: `wifi_companion.conf`, `wifi_ota.conf`, `observer.conf`, `repeater_uplink.conf`. Both restore what every
build ran before the bump. The stack's work goes back on the 4 KB system work queue, whose measured peak is about
1.1 KB; SACK buys nothing on one LAN client exchanging small companion frames or an MQTT session. The Linux build
uses offloaded sockets and has neither. Levers in reserve like ACL flow control (§24): switching either back on
needs the DRAM found elsewhere first.

## 28. `start gdfu.proxy`: the GDFU Companion Bootloader's proxy from the firmware (2026-12-17)

The GDFU Companion Bootloader (`gdfu-bootloader`, `GFSK_DFU_COMPANION=1`) runs its BLE-to-GFSK proxy when it is
entered with GPREGRET 0xA8, the same magic `start ota` writes. `start gdfu.proxy` makes that explicit: it reboots
through `REBOOT_OTA` only when `ZephyrBoard::gdfuBootloader()` finds the Companion Bootloader, and refuses
otherwise, so a GDFU target bootloader is not put into radio DFU and a stock bootloader not into BLE DFU by a
command that names the proxy.

- **Detection.** `gdfuBootloader()` scans the `uf2_partition` (devicetree `PARTITION_ADDRESS`/`PARTITION_SIZE`,
  0xF4000-0x100000 on both nRF52 maps) for the strings each GDFU image links: `GDFU-RF:` is the target's band
  marker (`dfu_transport_radio.c`), `GDFU 0x` the Companion Bootloader's BLE name prefix (since 2026.12.3).
  Checked against the images built from the fork on 2026-12-17: companions carry `GDFU 0x` only, the target
  `GDFU-RF:` only. Cached: the partition only changes through a bootloader update, which reboots. Gated on the
  partition existing, so non-nRF52 builds answer "no GDFU Companion Bootloader".
- **Return.** The proxy hands the board back by itself (bootloader side, 2026.12.4 fork): DFU button held while no
  update runs, 10 min with no app connected, 1 min after a completed update; it writes `DFU_MAGIC_SKIP` and resets.
  Older Companion Bootloaders stay in the proxy until reset.
- Upstream MeshCore (`dev`, checked 2026-12-17): `NRF52Board::startOTAUpdate()` reboots any `gdfu-` bootloader
  with 0xA8 and replies the target ID, as our `start ota` does; it has no proxy-specific command.
- Built for `wio_tracker_l1` (companion) and `rak3401_1watt` (repeater). Not run on hardware yet.

## 29. ESP32 USB Serial/JTAG: input sent during the start left the console deaf (2026-12-21, PR #136)

Reported and fixed by xejarque on a Heltec WiFi LoRa 32 V4.3 repeater: a command sent while the board was
starting was never answered, nor was any later one, also after an RTS reset. Affects every board whose console or
KISS port is the ESP32's own USB Serial/JTAG (S3 and C-series).

- **Cause.** Zephyr's `serial_esp32_usb_irq_rx_enable()` clears `SERIAL_OUT_RECV_PKT` before unmasking it, and the
  ISR clears only unmasked bits. A packet that arrived while RX was masked (before the first enable, or while a
  full ring had RX paused) loses its interrupt, stays in the OUT FIFO, and the peripheral takes no further packet
  until it is read. The FIFO survives an RTS reset, so the next boot starts deaf too. Evidence over JTAG (OpenOCD +
  gdb): main idle in `k_event_wait`, `USB_SERIAL_JTAG_EP1_CONF` = 6 (OUT data available), `INT_RAW.SERIAL_OUT_RECV_PKT`
  clear; `esptool flash-id` (ROM loader drains the FIFO) brought the console back until the next early input.
- **Patch `patches/zephyr/0023-serial-esp32-usb-rx-enable-waiting-data.patch`** (sole owner of
  `drivers/serial/serial_esp32_usb.c`): after unmasking, if a callback is set and the RX FIFO holds data, call it
  once under `irq_lock()`, as `irq_tx_enable()` already does unconditionally. Checking the FIFO rather than keeping
  the latched bit also covers bytes that arrived before the driver started.
- **Consequence for callbacks.** Re-enabling RX now runs the callback in thread context. Every RX callback must
  leave its loop when it pauses on a full ring, since `irq_rx_ready()` stays true with RX off: `cli_uart_isr()`
  (servers) already did; `ZephyrUartStream::isr()` (KISS, §21) got the `break` in the same PR, else `read()` would
  spin under `irq_lock()`. The companion's `usb_uart_isr()` and the observer's `cli_uart_isr()` always read the
  FIFO, so they cannot spin.
- **Tests.** `UNIT-ESPUSB-001..003` extract the function from the patch at configure time
  (`tests/support/extract_sx126x_helpers.py`) against fake low-level calls: callback runs, under the lock, when
  data waits; not with an empty FIFO or without a callback; a callback that pauses RX leaves it paused.
- **Verification.** Reproduced and fixed on the V4.3 repeater (sysbuild, app image only): without the patch `ver`
  sent during the start was never answered, nor anything after; with it, answered. Built for V4.3 and XIAO
  ESP32-C3 repeaters, XIAO ESP32-C3 and RAK4631 KISS modems, RAK4631 companion; no image size change. The KISS
  change was not run on hardware.
- **Upstream Zephyr.** `main` has the same code (checked 2026-12-21); open issue zephyrproject-rtos/zephyr#130031
  (filed 2026-12-18, a contributor has taken it, no PR yet). Drop 0023 at the bump that brings a fix, if that fix
  also serves waiting data on enable.
- **0023 retired (2026-12-27, Zephyr pin `475e3623431`).** Upstream `91fd82bee2d` calls the callback on enable when the
  FIFO holds data, with the unmask and the check under one `irq_lock()`. It also makes `irq_rx_ready()` false while RX is
  disabled, so a callback that pauses RX can no longer spin; ours leave their loop anyway. The host tests went with the patch.
  The early-input case was not re-run on hardware with upstream's version.

## 30. `start gdfu`: an ESP32 repeater updated over GFSK radio (2026-12-22, PR #140, recrof; ADR 0021)

**Why.** A node out of WiFi and Bluetooth range can be updated by radio on nRF52, where the GDFU bootloader receives the
image. MCUboot has no radio driver and is written once over USB, so on ESP32 the application does it.

**Shape.**
- `start gdfu` (`CommonCLI`) replies `OK: 0x<target id>` (last 4 bytes of the MAC), stores a request in `.rtc_noinit`
  (magic, band, TX power limit) and reboots. `server_main()` takes the request before the mesh starts, turns display
  and GPS off, runs `gdfu_target_run()` and resets. Nothing else uses the radio, the RAM or slot1 meanwhile.
- `adapters/ota/gdfu_session.c`: frame codec and session, no hardware, behind `struct gdfu_session_ops`.
  `gdfu_inflate.c`: the ROM's tinfl as a stream with a 32 KB window. `gdfu_target.c`: radio, slot and request.
- The driver side is LLD 03 §39, the package and the board ID LLD 01 §23.

**Session.** Beacon every 5 s. START, then SET_TX_POWER, where the fast link is agreed, then DATA (the init packet first,
then up to 192 bytes a frame), then FINISH. A session without a frame for 30 s goes back to advertising; 10 minutes
without a session leave the mode; after FINISH the target answers repeats for 12 s, then resets. On the fast link only
the last frame of a burst is answered, and the answer names the offset to resend from.

**What makes an image acceptable.** The init packet names our board ID, the image starts with the MCUboot magic, the CRC-16
of the bytes received matches, the zlib stream is complete, and slot1 reads back with the CRC-32 of what was written.
Only then `boot_request_upgrade(BOOT_UPGRADE_PERMANENT)`. Until then the running firmware is untouched. A plain image
is taken as well as a zlib one. Nothing is signed, as with the other OTA paths (ADR 0021).

**Erase.** This took three versions, and the reason is in the flash driver: `esp_flash_erase_region()` uses the 64 KB
block erase only at an address on a 64 KB boundary with at least 64 KB left, and 4 KB sectors otherwise. Our slot1
starts on no such boundary (0x1D6000, 0x1D8000, 0x3D6000, 0x7D6000).

| Version | START on the T-Lora C6 (slot 0x1C8000) | Problem |
|---|---|---|
| whole slot in one call | 7.3 s | about 32 s expected on the 0x7C6000 slots |
| twice the announced size, 64 KB pieces counted from the slot start | about 10 s | every piece became 16 sector erases |
| the same range in one call, ending on a flash block (`92ab9173`) | 4.8 s | none |

- The announced size is the compressed one, and the image is less than twice that (packages were 57-62 % of the image).
  `store()` erases the next flash block if an image does reach further; the proxy resends what was lost meanwhile.
- `op_begin()` first erases from the block the MCUboot trailer starts in to the end of the slot, so the trailer is
  clear before the upgrade request.
- The limits it has to meet are on the other side: the proxy sends START up to five times, 15 s apart, but ends the
  session 30 s after the first (`gdfu_proxy_start_session()` refuses to re-arm an open session), and the GDFU app
  gives up after 25 s (`lib/dfu.ts`).

**TX power.** The proxy may ask for 10 to 22 dBm, and the mode starts at 10. The Station G2 has an amplifier of about
20 dB behind the radio and no `CONFIG_ZEPHCORE_MAX_TX_POWER_DBM` in its `board.conf` (default `tx` 6). The limit is
therefore the node's own `tx` setting, stored with the request, and the board's cap if that is lower. A node with a low
`tx` is that much harder for the proxy to hear.

**RAM.** `struct gdfu_inflate` is 43,772 bytes, taken from the libc heap (the RAM left after the link), not from the system
heap, which is the WiFi driver's. Without it the node leaves the mode before the slot is touched. Static cost about
1.9 KB. Free libc heap, `dev` at `5c287348`, before the target's own static data: XIAO C3 repeater 106,960; XIAO C3
companion 46,464; Heltec V4, T3S3 and XIAO S3 companions 96,444 to 102,484.

**Companions are left out** for that reason: the XIAO C3 one kept less than 1 KB. Most of them update over BLE (§23); the
Heltec V3, Wireless Tracker and C6 ones only over USB. A 16 KB window (`wbits=14`) would free 16 KB for 0.6 % more
package (Station G2 repeater image of 886,060 bytes: 529,582 with 32 KB, 532,788 with 16 KB, 536,559 with 8 KB). Not
done, and not checked whether the ROM's tinfl takes the smaller buffer.

**Measured by the author** on `92ab9173` (the PR's `47f46fd`), from a GDFU proxy, fast link active, new image booted and identical in flash:

| Board | START | Transfer | Package / image |
|---|---|---|---|
| XIAO ESP32-C3 repeater | 4.5 s | 79 s | 499,368 / 868,380 |
| Station G2 repeater (8 MB slot) | 1.4 s | 90 s | 535,564 / 886,108 |
| T-Lora C6 repeater | 4.8 s | 123 s | 548,216 / 885,244 |

**Verification here.** Review only: host tests 338/338 with sanitizers on `35a19f2a` (the PR's `68e8aff0`; UNIT-GDFU-001..019,
UNIT-SX126X-STOP-005); a stored-blocks stand-in replaces the ROM's inflater there. Not run on our bench. No full update
has been sent with the TX power limit in place; the author read the resulting 6 dBm on the Station G2.

**Upstream MeshCore** (`dev`, checked 2026-12-22): only the nRF52 handoff to the GDFU bootloader, in
`NRF52Board::startOTAUpdate()`; nothing for ESP32. PR #132 adds the same command for nRF52 and also edits
`CommonCLI.cpp` and `docs/CLI_commands.md`.

## 31. TCP companion: a new client replaces the old; no lock on the main thread (2026-12-24, audit 05 items 3.4, 3.5, 3.11, 3.18)

Closes what section 22 left open, with less than its rework.

- **Takeover.** The listener accepted only after the current client's receive loop ended. A phone that left the WiFi
  without closing holds that loop until a send to it fails, which on a quiet mesh can take very long. `sock_recv_all()`
  now polls the client and the listening socket together and ends the loop when a connection waits
  (`-ECONNABORTED`); the usual path closes the old client and accepts the new one. Upstream's `SerialWifiInterface` does
  the same. Two apps that both reconnect by themselves will take the link from each other, as upstream.
- **Main thread.** `tcp_link_up()` took `sock_mu`, which the drain holds through a send: up to 2 s per attempt, twice for
  one frame. `client_fd` is an `atomic_t` now, still written under the lock, and the link check only reads it.
- **Unchanged:** the lock is still held across a send, and the TX path may still close the socket; the listener then sees
  `POLLNVAL` or an error and ends its loop. `zsock_shutdown(SHUT_RDWR)` is still not supported by Zephyr for TCP
  (section 22), and disabling the transport still has no runtime caller.
- **Checked** with the real old and new source on Linux sockets (scratch harness, ASan/UBSan): a second client is served
  although the first is silent, or stuck inside a frame (old: never); longest wait of the main thread with a client that
  does not read 4,046 ms before, 0 ms after. Not run on Zephyr's own TCP stack or on a board yet: repeat
  `stallclient.py` and a phone that leaves the WiFi.
- **WiFi limits.** Every place that stores a network name or password refuses what WPA2 does not allow
  (`zc_wifi_ssid_valid()`, `zc_wifi_psk_valid()`: 1-32 bytes; empty or 8-63). Zephyr refuses such a request with
  `-EINVAL`, and the station then retried every 10 s forever. A 64-digit hex key was never usable: the field holds 63.
- **JSON.** `meshcore_json_escape()` escapes the node name in the packet and status messages; `isValidName()` allows `"`.
  UNIT-MQTT-002.

## 32. BLE audit with a PC dongle (2026-12-25)

Realtek 5.0 adapter, Windows 11, bleak; T1000-E (nRF52840, Zephyr controller) and XIAO ESP32-S3 (Espressif controller), scripts in
a bench script. Asked for because users report missing packets.

**No message is lost between the radio and the app.** Numbered channel messages from a second node, counted at the node's radio and in the app:

| Case | T1000-E | XIAO |
|---|---|---|
| steady link | 40 of 40 | 40 of 40 (one twice) |
| random disconnects, some right after asking for a message | 40, 38 of 40, 38 | 40, 38 of 40, 38 |
| PC radio switched off | 35 of 35 | |
| app reading 300 contacts without a pause | 180 of 180 | 60 of 60 |

The message stays in the offline queue until the app asks for the next one. 40 commands written at once without a response are all answered.
Odd input, frames over 176 bytes and a wrong PIN are refused cleanly; an unpaired client is dropped after 13 s; advertising is back within 1 ms of a disconnect.
Contact dump of 300: 1.26 s and 0.73 s. Failures that turned out to be Windows: it keeps a link 4 s after its last user, then drops it under the next connect
(`operation was canceled`, reason 0x13), and now and then fails a pairing without contacting the node.

**Fixed: a bad 32 kHz crystal drops the link 5 s after every sync.** The controller opens its receive window for a connection event as wide as the declared clock accuracy
(`k32src-accuracy-ppm`, binding default 50) times the time since the last event. After the sync the node asks for its slow timing (45 ms, latency 4: 225 ms between
events), and a clock further off than the window misses every event until the supervision timeout. A build that shifts the controller's timing by N ppm:

| clock error | declaring 50 ppm | declaring 500 ppm |
|---|---|---|
| +276, +400, +600, +700, -300, -500 ppm | holds | |
| +800 ppm | **lost 5.1 s after the sync, 3 of 3** | holds |
| +1000 ppm, -700 ppm | | holds |

- That is the report in issue 102 (GAT562 30S Card: connect, sync, 5 s idle, disconnect, again and again; the Pod with the same board and firmware is fine). Not confirmed:
  nobody has measured a Card's clock. A board with no crystal at all is further off than any window and needs `k32src = "rc"`.
- **That table flatters 50 ppm (measured 2026-12-28):** the window is our declared error plus the peer's, and the test PC declares 500 ppm for itself. With a peer that declares 20
  (forced in the controller; RAK4631, 45 ms, latency 4, 9 s idle after the sync):

  | declared | held at | lost 5 to 8 s after the sync at |
  |---|---|---|
  | 20 ppm (upstream MeshCore on a crystal, 250 on RC) | -150, +150, +200 | -250, -350, +300 |
  | 50 ppm (Zephyr's default) | +200, +280 | -200, -280, -350, +350 |
  | 150 ppm | +280, +350 | -350, -450, +450 |
  | 250 ppm | +350, +450 | -450, -550, +550 |
  | 500 ppm | -700, -500, +500, +700 | |

  So a node holds about 100 to 200 ppm more than it declares, less on a slow clock.
- **500 stays, one value for every nRF board (2026-12-28).** It is the worst class Bluetooth allows, the figure Zephyr's binding gives for an nRF52 on its RC oscillator (250 on
  other SoCs), and 50 fails 200 ppm slow with an accurate phone while real boards are 276 off. Radio wait per idle event 295 us against 138 to 157 at 50 ppm, one event per
  225 ms. Answer times over the link are the same (median 15 ms at 7.5 and 15 ms intervals). It does not correct the clock itself: such a node still drifts (LLD 10 section 28).
  ESP32 has its own controller on the main crystal. As a central (Radiacode) the node tells the peer 500 ppm, which then listens a little longer.
- **Change:** `boards/common/nrf_lfclk.overlay` declares 500 ppm on every nRF52 and nRF54L board (nothing but the BLE controller reads it). Cost, calculated: 0.2 ms more
  receive per 225 ms, about 5 uA while connected. The per-board 250 (promicro_sx1262, me25ls02) and 20 (xiao_nrf54l15) are gone.
- `promicro_lr2021` ran on a crystal it does not have (same module as promicro_sx1262): now on the calibrated RC. Not in the release matrix.
- Crystals measured so far: repeater A +276 ppm (LLD 10 §28), the bench T1000-E about +104 ppm. Both are inside the old window at close range; on the T1000-E the change
  makes no difference (7 against 5 events missed of 180).
- The connection parameters themselves are untouched. ESP32 has its own controller and is not affected.

**Fixed, small.**
- `set name` on the command line did not change the advertised name until a reboot, unlike the app and the menu (`CommonCLICallbacks::onNodeNameChanged()`).
- The GAP device name is read-only for the peer, as the config comment said: `CONFIG_BT_DEVICE_NAME_GATT_WRITABLE=n`.
- `recycled()` decided by a flag whether to restart advertising; switching Bluetooth off for a minute left it set, and the next disconnect then stayed invisible until the 5 s
  watchdog. It now looks at `adv_running`. From reading; needs the button or menu, not reproduced.
- The main thread used `current_conn` without a reference while the Bluetooth thread can drop it (`conn_get()`). From reading.

**Left.**
- Pairing is Secure Connections only and always was; the config comment claimed the opposite. Peers with Bluetooth 4.0/4.1 cannot pair, with upstream they can.
  Allowing legacy pairing costs 1.5 KB flash, 128 B RAM. Decided 2026-12-25: stays 4.2 and up.
- A frame put into the send queue in the microseconds after a disconnect stays there and opens the next session. 0 of 28 tries.
- One disconnect with reason 0x28 (Instant Passed) in about 40, as the PC was leaving; the controller follows the specification. None in a 15 min soak on both boards (116 requests, all answered).
- Not tested: phones, buttonless DFU, BLE OTA.

## 33. Espressif BLE controller sized for one connection (2026-12-27, Zephyr pin `475e3623431`)

Upstream `fea0add7e91` and `c0869024187` cut the controller defaults to one connection. We keep them: every build has
`BT_MAX_CONN=1`, one advertising set and, on servers with a Radiacode, one central link.

- S3/C3: `ESP32_BT_CTLR_LE_MAX_ACT` 6 to 4 (each activity about 830 B of heap). Classic ESP32: `LE_MAX_CONN` 3 to 1.
- C6: `ESP32_BT_LE_MAX_CONNECTIONS` 3 to 1. The controller no longer reads `BT_BUF_ACL_TX_COUNT` (12) and
  `BT_BUF_EVT_RX_COUNT` (14) but its own `ESP32_BT_LE_ACL_BUF_COUNT` (10) and `ESP32_BT_LE_HCI_EVT_HI_BUF_COUNT` (11). The host takes
  its credit count from the controller's reply, so the difference costs two buffers in flight and a log warning.
- C6 with Wi-Fi: the MSYS pools are allocated at init (`7a0f2f78828`), so Wi-Fi traffic cannot starve BLE; Wi-Fi dynamic
  buffers are capped at 16 (`ac7d13b7f6c`), as `zephcore/Kconfig` already does on the S3 without PSRAM. The heap reserve drops
  from 50,000 to 37,888 B, which is where the 8.7 KB of free RAM comes from. Not measured on C6 hardware.
- `HEAP_MEM_POOL_ADD_SIZE_ESP_BT` on S3/C3 rises from 25,600 to 33,792 B, but the sum of the reserves stays below our
  explicit `HEAP_MEM_POOL_SIZE`, so the heap keeps its size there.

## 34. nRF companions restart in the BLE controller (2026-12-28, cause found, patch 0024)

A RAK3401 1W companion restarted about ten times a day ("Restarted: SOFTWARE"). `get pwrmgt.bootreason`: `crash 36, pc 0x00051d3a` = the development assert
in `lll_conn_peripheral_is_abort_cb()` (`lll_conn.c:230`): one connection event ran into more than four later ones. Same assert, peripheral with a phone, in Zephyr issue
106450 (akscram, 2026-05), not explained there; Zephyr main still has the code on 2026-12-28.

**Cause.** When two connection events meet, the later one waits (`defer`) and is set up in a hurry. `lll_preempt_calc()` accepts a start `HAL_TICKER_CNTR_CMP_OFFSET_MIN` = 2 RTC
ticks ahead, but `radio_tmr_start()` moves the start one tick earlier when the sub-tick remainder is under 1 us (`hal_ticker_remove_jitter()`). One tick ahead the RTC compare never
fires. The radio stays off, no interrupt ends the event, five more events arrive and the assert reboots. Trace kept over the reboot, 3 of 3: compare 1 tick ahead when written,
`EVENTS_COMPARE[2]` 0, event timer 0, radio state 0.

**When events meet.** An event listens for up to one interval (widening is capped at half an interval each side), and widening grows while the phone is silent. With a phone that
declares 500 ppm, in seconds of silence: 7.5 ms interval 3.4 s (own 500), 4.5 (250), 6.2 (50); 15 ms 7.1 s (own 500). So the ppm only moves the moment; with a 10 s supervision
timeout 50 and 20 ppm restart too. RAK4631, PC declaring 500 ppm, silence timed in the controller:

| own ppm, interval, silence | without the patch | with it |
|---|---|---|
| 500, 7.5 ms, 4.7 s | restart 7 of 7 | 0 of 6 (about 93 late events dropped per run) |
| 250, 7.5 ms, 4.7 s | 1 of 2 | |
| 50, 7.5 ms, 4.7 s | 0 of 3 | |
| 50 and 20, 7.5 ms, 9.5 s | 1 of 2 and 1 of 1 | link timeout came first (Windows kept 5 s) |
| 500, 15 ms, 9.5 s | 2 of 2 | 0 of 3 |
| 500, 11.25 / 15 / 45 ms, 4.7 s | 0 of 2 each | 45 ms: 0 of 1 |

**Fix.** `patches/zephyr/0024-bt-ctlr-preempt-jitter-tick.patch`: `lll_preempt_calc()` counts that tick, so such an event is dropped as late (`defer` set, no assert) and the next one
runs. Shared by every nRF SoC and BLE role.

**Both asserts off on every nRF board (2026-12-29, maintainer's decision).** `BT_CTLR_ASSERT_DEBUG=n` and `BT_CTLR_ASSERT_OVERHEAD_START=n` (visible only with `BT_CTLR_ADVANCED_FEATURES=y`) in
`nrf52_common.conf` and `nrf54l_common.conf`. A hung or late event is dropped and the link goes on; before, the node rebooted, the second assert without a crash record. Field proof: the
RAK3401 below, 36 hangs, no restart. The asserts that guard memory (`LL_ASSERT_ERR`) stay. This contains the second hang, it does not explain it.

- **Corrected:** this section first said the 500 ppm of section 32 was not the cause. It is not the bug, but it brought it inside the usual 5 s timeout; 1.19.1 declared 50.
- **After a silence the link may still end with 0x28 (instant passed):** the central scheduled a link-layer update for an event the node did not hear. Required by the standard, and
  independent of the ppm (alternating runs, 3 s silence).
- **The RAK3401 has a different hang (field data 2026-12-29), cause open.** Test image with both asserts off, no restart since it was flashed:
  `FIRE 36 maxiter 4 cancel 129 | other 0 tx 0 radio 12 ticks 4959 | defer 144 events 1023002`. The last hang had radio state 12 (TXDISABLE), not 0: the radio had started, sent, and never
  reported the end. 144 deferrals are exactly 4 for each of the 36 hangs, so no two events ever just met there, which is what patch 0024 is about (on the bench that gives a hundred
  single deferrals). 4959 ticks = 151 ms = 5 events at 30 ms. Each hang was dropped and the link went on. So 0024 is not expected to stop its restarts; the two asserts off do.
  Zephyr's fix for a race in the software RX/TX switch timer (d2c10197901, nRF52 included) is already in that build.
  **Not reproduced on the bench (2026-12-29):** RAK4631, PC dongle, 2M, 7.5 ms, latency 0, encrypted, idle and traffic mixed, 60 min: 0 hangs in 480,692 events, where its rate
  (36 in 1,023,002) gives 17. Next: the recorder (a bench script: PHY, PPI, timers, radio events of the last four hangs) on the RAK3401 itself.
- Not the cause: flash writes under a live link (77 in 25 s, no overlap).
- Tools: a bench script: `ppm_zephyr.diff` + `ppm_zephcore.diff` (measuring code, `dk`/`dc`/`tr` commands), `hold.py`, `crash.py`, `speed.py`; the older `inst*.py`.

## 35. Coded PHY removed (2026-12-28)

`CONFIG_BT_CTLR_PHY_CODED=y` was set on nRF52 and nRF54L since d8ca96c9 (2026-02-25) and nothing ever asked for that PHY: the node leaves the choice to the phone, and ESP32
companions run without it. Off now, Zephyr's default. RAK4631 companion: 1,088 bytes of flash and 256 of RAM less. A phone that asks for it stays on 1M or 2M. 2M and the
251-byte packets stay. It is not the fix for section 34: plain Zephyr restarts without it too, less often.

## 36. Classic ESP32 on MCUboot; a wired companion on every ESP32 board (2026-12-29, maintainer's decision)

**Why.** [Flasher issue 26](https://github.com/meshcore-dev/flasher.meshcore.io/issues/26): the T-Beam was the one released
ESP32 board on simple boot, its plain `.bin` belongs at 0x1000, and the MeshCore flasher writes app-only files to 0x10000,
into the middle of the running image. Decision: make it like the others, one full flash for existing nodes is acceptable.

**What had kept it on simple boot.** The companion overflowed `dram0_0_seg` by 43 KB under MCUboot. The cause is one default:
`SOC_ESP32_REGION_1_NOINIT` (`.noinit` in the second DRAM bank) is `n` with `BOOTLOADER_MCUBOOT`; the commit that added it
gives no reason. MCUboot does not load that section and both boot modes share one map of the bank (`memory.h`), so
`zephcore/Kconfig` turns it on. The system heap stays in the first bank, so the T-Beam keeps 32 KB (60 KB: 22 KB over).

**Layout.** `partitions.overlay` for `ttgo_tbeam` and `ttgo_lora32`: MCUboot 0x1000..0x10000 (51,200 B of 61,440 used), two
slots of 0x1D0000 from 0x10000, `lfs` and `storage` unmoved. MCUboot is built in DIO mode there, as the PICO-D4 needs.
WiFi OTA, BLE OTA and GDFU lost their classic-ESP32 exclusion. `build.sh` packs every ESP32 board the same way.

**Wired companion.** `CMakeLists.txt` adds `serial_companion.conf` to a non-debug companion whose `board.overlay` names a
`zephcore,companion-uart` and has no USB OTG. New: T-Beam, LoRa32, ThinkNode M9 (`uart0`, bridge), XIAO C3 and C6, T-Lora C6,
Wireless Tracker (`usb_serial`); the Heltec V3 named one already. Without DTR a session ends only at reboot, so an app that
came after a text console got no replies; `usb_session_begin()` now lets a binary frame take over a text session there
(`UNIT-WIRED-001/002`). The reverse stays: a console opened after an app needs a reboot, since bytes of a broken app frame
must not be read as commands.

| Companion, sysbuild | Contacts | DRAM (first bank) | Spare |
|---|---|---|---|
| T-Beam, BLE OTA | 140 | 95.2% | 6.7 KB |
| TTGO LoRa32, BLE OTA | 50 | 95.2% | 6.8 KB |
| Heltec V3, WiFi | 110 to 100 | 99.4% | 2.2 KB |
| Wireless Tracker, WiFi | 100 to 75 | 99.5% | 2.0 KB |
| XIAO C6 / T-Lora C6, WiFi | 250 | 96.6% / 96.5% | 16.8 / 17.3 KB |
| XIAO C3, BLE OTA | 250 | 89.0% | 39.5 KB |
| ThinkNode M9, WiFi, BLE OTA | 250 | 83.0% | 64.9 KB |

T-Beam repeater with WiFi OTA and GDFU: 78.7%. WiFi companion at 100 contacts: Tracker V2 22,056 B over, XIAO C3 41,392 B,
T-Beam 52,912 B (and 384 B in the second bank); a contact is 154 B, so contacts do not pay for it.

**Verified.** Host tests 382/382. Bench: XIAO ESP32-S3 with the wired companion on `usb_serial` instead of USB OTG: console, then the app
on the same boot, repeated contact dumps, close and reopen; the protocol golden run against the USB OTG image: 133 steps,
0 differences.
**Not run on hardware:** any classic ESP32 (MCUboot boot, WiFi OTA, BLE OTA, GDFU), and the wired companion on a real
USB-UART bridge or on a C3/C6.
