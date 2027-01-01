<!-- Published copy of the maintainer's working notes for this area; local bench details removed. -->
# LLD 02 — Core Mesh Engine

> Slice 2 of the restructure program. Status: **Pass A + Pass B complete (2026-09-23)**, verified on 10 builds and on hardware, uncommitted.
> Class (HLD §9): **Shared** — ported from Arduino MeshCore; upstream fidelity is a design goal here.
> Upstream reference: a local script @ `c423dece` (dev, 2026-09-23). Only one upstream core
> change since the Phase 0 baseline `0ec5ed5f`: `61be7084` adds `MainBoard::loop()`.

## 1. Purpose and scope

The protocol engine every role shares: packet format, TX/RX scheduling, routing, dedup, crypto primitives, the
static packet pool, and the ZephCore adaptive contention window.

| File | Lines | Upstream counterpart |
|---|---|---|
| `src/Dispatcher.cpp`, `include/mesh/Dispatcher.h` | 767 + 179 | `src/Dispatcher.*` |
| `src/Mesh.cpp`, `include/mesh/Mesh.h` | 794 + 112 | `src/Mesh.*` |
| `src/Packet.cpp`, `include/mesh/Packet.h` | 124 + 92 | `src/Packet.*` |
| `src/Identity.cpp`, `include/mesh/Identity.h` | 271 + 106 | `src/Identity.*` |
| `src/Utils.cpp`, `include/mesh/Utils.h` | 282 + 50 | `src/Utils.*` |
| `src/StaticPoolPacketManager.cpp`, `.h` | 215 + 28 | `src/helpers/StaticPoolPacketManager.*` |
| `include/mesh/SimpleMeshTables.h` | 69 | `src/helpers/SimpleMeshTables.h` |
| `helpers/RoutingPolicy.h` | 91 | `src/helpers/RoutingPolicy.h` |
| `include/mesh/MeshCore.h` | 32 | `src/MeshCore.h` (constants **and** MainBoard/RTCClock upstream) |
| `include/mesh/Board.h`, `RTC.h`, `Clock.h`, `RNG.h`, `Radio.h` | 49+32+17+24+111 | split out of upstream `MeshCore.h`, `Dispatcher.h`, `Utils.h` |
| `src/ContentionTracker.cpp`, `include/mesh/ContentionTracker.h` | 236 + 106 | none (ZephCore extension) |
| `include/mesh/Maintenance.h` | 50 | none (ZephCore: deadline-driven maintenance) |
| `include/mesh/LoRaConfig.h` | 21 | none (upstream keeps radio defaults in the example apps) |
| `include/mesh/RadioIncludes.h` | 36 | none (ZephCore composition helper) |
| `include/mesh/stm32_cmsis_fixup.h` | 47 | none (STM32 CMSIS macro collision) |

**Not in scope:** radio adapters and drivers (slices 3–5), role classes (6–7), the event loops that drive
`loop()` / `maintenanceLoop()` (7b).

## 2. Arduino mapping — how much we really diverge

Phase 0 measured line similarity; that overstated divergence because the shared files were **reformatted** to
Zephyr style (braces, tabs, `T *p` vs `T* p`, `NULL`→`nullptr`, license headers). Measured at the statement level
with comments, whitespace, includes and log calls stripped:

| File | Semantic similarity | What actually differs |
|---|---|---|
| RoutingPolicy.h | 100% | nothing |
| Packet.h / SimpleMeshTables.h / Identity.h | 85–90% | minor |
| Packet.cpp | 80% | intentional: `writePath`/`copyPath` take a source bound; zero-hop `copyPath` fix; `readFrom` bounds; hash via `Utils::sha256` |
| Mesh.h / Mesh.cpp | 64% / 57% | **mostly function ORDER and C++ spelling**; real: contention tracking, initial flood jitter, adaptive delays, maintenance deadlines, hardening |
| Dispatcher.h / .cpp | 50% / 48% | real: RX-busy + final gate, LBT starvation escalation, computed (not wall-clock) airtime, `isTxActive` race fix, admin duty-cycle exemption, deadline maintenance, inline packet logging |
| StaticPoolPacketManager | 36% | real: static pool (no heap), priority eviction, reschedule/peek APIs; upstream's **inbound queue** (score-based RX delay) removed on purpose |
| Identity.cpp / Utils.cpp | 36% / 22% | platform: crypto backend swapped (monocypher + Zephyr) — expected |

Script: a one-off semantic diff, not in the repo.

**Deliberate divergences** (keep, document): adaptive contention window, RX-busy gating + CAD recovery, LBT
starvation self-unmute, computed airtime for duty budget, `isTxActive` completion race, admin duty-cycle exemption,
static pool, deadline-driven maintenance, input-bounds hardening.
**Accidental divergences** (candidates to remove): function order, identifier spelling, header split, removed
upstream `MainBoard` members, one reversed length guard (§10).

## 3. Public interface

- `mesh::Dispatcher` — `begin/loop/maintenanceLoop/msUntilNextMaintenance`, `sendPacket`, `obtainNewPacket`,
  `releasePacket`, stats getters, `setTxQueuedCallback`, `setWakeCallback`, `notifyWake`. Subclass hooks:
  `onRecvPacket`, `log*`, `getDutyCyclePercent`, `getCAD*`, `getTxStarvationDuration`, `onCadOffsetChanged`.
- `mesh::Mesh : Dispatcher` — `create*` packet factories, `sendFlood/Direct/ZeroHop`, `self_id`, and ~20 virtual
  `on*Recv` / `search*` / policy hooks (`allowPacketForward`, `filterRecvFloodPacket`, `getRetransmitDelay`,
  `passivelyTrackFloods`, `getInitialFloodJitter`, …) that the roles override.
- Interfaces the core consumes: `Radio`, `MillisecondClock`, `RNG`, `RTCClock`, `PacketManager`, `MeshTables`
  (`MainBoard` is declared in the core but used only by roles).

## 4. Execution context

Everything here runs on the **mesh thread** (HLD §6). One cross-context entry point: `notifyWake()` (posts an
event). `sendPacket()` is called only from the mesh thread: transports, UI, GPS and timers off it only post events,
and the event loop does the send (traced 2026-11-19; until then this section said companion transports enqueued
from the system work queue, which the code does not do). No locks in the core; the packet pool is not thread-safe
and must only be touched from the mesh thread. `sendPacket()` still fires the TX-queued wake for a delay of 0,
because a UI action does not itself run `loop()`.

## 5. State machines

**TX** (`Dispatcher::checkSend`, one pass per `loop()`):

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> DutyGate: outbound due
    DutyGate --> Idle: budget short (own admin packets exempt) → wake later
    DutyGate --> RetryHold
    RetryHold --> Idle: before next_tx_time → wake then
    RetryHold --> BusyGate
    BusyGate --> Idle: isReceiving / !ready → wait for RX end, fallback backoff (§18, §19)
    BusyGate --> Recover: busy > 10 s, no RX ended → ERR_CAD_TIMEOUT
    Recover --> FinalGate: recoverRxState(), try TX
    BusyGate --> FinalGate
    FinalGate --> Idle: busy / txActive → requeue + backoff
    FinalGate --> Sending: startSendRaw ok
    FinalGate --> Idle: LBT refused → requeue, wider backoff; streak > 60 s → cadRelaxOnTxStarvation()
    Sending --> Idle: isSendComplete → charge computed airtime
    Sending --> Idle: expiry && !isTxActive → requeue once, then drop
```

**RX:** drain ring → `tryParsePacket` → score/airtime → `Mesh::onRecvPacket` → action RELEASE / HOLD /
RETRANSMIT(pri, delay). No inbound queue (upstream's score-based RX delay is replaced by the contention window).

## 6. Data owned

| Item | Size | Notes |
|---|---|---|
| Packet pool | 32 × `Packet` (~260 B) ≈ 8.3 KB | static; `POOL_SIZE`/`QUEUE_SIZE` 32 |
| Dedup table | 160 × 8 B = 1.3 KB | `SimpleMeshTables`, ring |
| Contention ring | 24 entries ≈ 260 B | |
| Dispatcher state | < 100 B | counters, streak timers, budget |

## 7. Configuration

No Kconfig in the core itself. Compile-time constants: `MeshCore.h` sizes, `POOL_SIZE`, `MAX_PACKET_HASHES`,
contention constants, `RADIO_STALL_THRESHOLD_MS`, CAD retry/max/starvation durations. Runtime: duty-cycle percent (virtual; 10% default). `LoRaConfig.h` holds default radio parameters — a
regional product choice (EU 869.618 MHz / 62.5 kHz / SF7), which upstream keeps in its example apps, not its core.

## 8. Dependencies

- In: every role (`app/`), `main_*.cpp`, radio adapters (implement `Radio`), UI (`ContentionTracker` query).
- Out: `lib/monocypher`, Zephyr logging (`LOG_*`), `sys_rand32_get` (Dispatcher base, dead — §10),
  `printk` + `sys_reboot` (crypto panic in `Utils.cpp`), `k_event` only in a comment.
- **`RadioIncludes.h` is included only by the four `main_*.cpp`** (composition roots). HLD violation V1 is therefore a
  misplaced header, not a real core→adapter dependency.

## 9. Invariants

1. On-air format and crypto are bit-compatible with upstream (HLD §2 — frozen interface).
2. Packet path is heap-free; the pool is mesh-thread-only.
3. `wasSeen()` is a pure query; every insert is an explicit `markSeen()`.
4. `isSendComplete()` is one-shot/consuming; state queries use `isTxActive()`.
5. Duty-cycle budget is charged with **computed** airtime, never wall-clock send duration.
6. A CAD busy is never transmitted over. RX-busy with no reception ending gets a recovery at 10 s (or three
   max-length packets; `recoverRxState()`, then the transmit tries
   the final gate and the driver's LBT); LBT refusals escalate and relax CAD one step per 60 s. Neither is a hard
   bound: a busy reading that survives an RX restart, or LBT already at its least sensitive step, keeps deferring
   (§18, open gaps).
7. Untrusted path/payload lengths are bounded before any copy (`writePath/copyPath` source bound).
8. A signature under a small-order public key never verifies (`Identity::verify`, §24), and no untrusted peer key of small order is taken for key exchange or an ACL entry (`Identity::isSmallOrder`, §25).

## 10. Known debt

- **Header layout differs from upstream.** Upstream: `MainBoard` + `RTCClock` in `MeshCore.h`; `MillisecondClock`,
  `Radio`, `PacketManager` in `Dispatcher.h`; `RNG` in `Utils.h`. Ours: five extra headers. Every upstream interface
  change must be re-mapped by hand.
- **`MainBoard` is missing upstream members** `handleCommand(command, sender_timestamp, reply)` (board-specific CLI
  commands — upstream's answer to what our `CommonCLI` does by including concrete adapters, HLD V2) and, since
  `61be7084`, `loop()`.
- **Shared files are reformatted and reordered** relative to upstream, which is most of the measured drift in
  `Mesh.cpp` and a large part elsewhere; ports are manual re-typing instead of patch application.
- **Reversed guard:** the direct-routed ACK branches read `ack_crc` without upstream's `payload_len` check
  (`Mesh.cpp:229-241`). Memory-safe (184-byte buffer) but can hand `onAckRecv()` stale bytes for a short ACK.
- **Inline packet logging** (~50 lines of `#if CONFIG_ZEPHCORE_PACKET_LOGGING` + `printk` in `checkRecv`/`checkSend`)
  despite `logRx/logTx` hooks existing for exactly this; plus 4 duplicated `PAYLOAD_TYPE_*` defines
  (`Dispatcher.cpp:15-20`).
- **`checkSend()` is ~300 lines** mixing duty gate, busy gate, recovery, final gate, LBT streak handling and hand-rolled
  serialisation that duplicates `Packet::writeTo()`.
- **Narrative comments:** incident history and commit references inline (e.g. `Dispatcher.cpp:492-510, 621-697`).
- **Dead code:** `Dispatcher::getCADFailRetryDelay()` base (uses `sys_rand32_get`; `Mesh` overrides it for every
  role). Upstream's base returns 200.
- **Core holds product defaults:** `LoRaConfig.h` (regional radio parameters) in `include/mesh`.
- **Stale docs:** `ARCHITECTURE.md` §4.5 describes an inbound queue and score-based RX delay that no longer exist;
  `Mesh.cpp` header says "minimal port for Phase 5".

## 11. Simplification candidates

Principle for Shared files, proposed: **fidelity to upstream beats local DRY and local style.** Do not
de-duplicate or restyle what upstream has; isolate what is ours.

| ID | Candidate | Evidence | Effort | Risk | Arduino | Behaviour | Decision |
|---|---|---|---|---|---|---|---|
| S2-01 | Move `RadioIncludes.h` out of `include/mesh/` to the composition layer (e.g. `src/RadioSelect.h`), next to its only includers. Fixes HLD V1. | 4 includers, all `main_*.cpp` | S | L | none | inert | |
| S2-02 | **Restore upstream header layout** for the shared interfaces (`MainBoard`/`RTCClock` → `MeshCore.h`; `MillisecondClock`/`Radio`/`PacketManager` → `Dispatcher.h`; `RNG` → `Utils.h`), ZephCore `Radio` extensions kept in a clearly fenced block. Delete the five split headers. | §10 | M | L | **converges** | inert | |
| S2-03 | **Add upstream `MainBoard::handleCommand()` and `loop()`.** `handleCommand` becomes the seam slice 7 uses to pull board-specific commands out of `CommonCLI` (HLD V2); `loop()` ports `61be7084`. | upstream `MeshCore.h:76-82` | S | L | **converges** | inert until used | |
| S2-04 | **Upstream-shaped Shared files:** restore upstream function order, identifier spelling and formatting in `Mesh`, `Dispatcher`, `Packet`, `Identity`(.h), `SimpleMeshTables`, `StaticPoolPacketManager`(.h), so a diff against upstream shows only intentional changes. Needs an exception to the repo's tab/Zephyr-style rule for Shared files, and a marker convention for our additions (e.g. `// ZEPHCORE:` blocks). Verified by per-function disassembly equality (function reordering changes layout, so byte-identical images are not expected). | §2 table | L | M | **converges strongly** | inert (per-function) | |
| S2-05 | **Packet logging → hooks:** move the two inline `printk` blocks into `logRx/logRxRaw/logTx` overrides (one small shared `PacketLogger` used by the roles); drop the duplicate `PAYLOAD_TYPE_*` defines. Output format unchanged. | `Dispatcher.cpp:15-20, 357-382, 556-572` | S | L | converges (upstream logs in `MyMesh::log*`) | log output identical | |
| S2-06 | **Split `checkSend()`** into private helpers (duty gate, busy gate, final gate, LBT refusal) keeping upstream's top-level skeleton visible; serialise with `Packet::writeTo()`. | `Dispatcher.cpp:410-717` | M | M (TX path) | neutral / converges | inert (verify), HW TX regression | |
| S2-07 | **Restore upstream's direct-ACK length guard.** | `Mesh.cpp:229-241` | S | L | converges | ignores short ACKs (as upstream) | |
| S2-08 | **Dead base `getCADFailRetryDelay`** → upstream's `return 200` (drops `sys_rand32_get` from the core). | `Dispatcher.cpp:112-118` | S | L | converges | inert (overridden) | |
| S2-09 | **Radio defaults out of the core:** move `LoRaConfig.h` to the role/composition layer (values unchanged). | upstream `examples/*/MyMesh.h` | S | L | converges (location) | inert | |
| S2-10 | **Comment diet in the core:** move incident narratives / commit references into this LLD and ADRs; keep ≤ 3-line rationale in code. | §10 | M | L | neutral | inert | |
| S2-11 | Fix stale docs (`ARCHITECTURE.md` §4.5, `Mesh.cpp` header). This LLD supersedes ARCHITECTURE §4 at graduation. | §10 | S | L | none | — | |

**Decisions (architect, 2026-09-23):** all of S2-01..S2-11 approved. S2-04 as *full upstream shape* (order, naming
**and** formatting). The principle "fidelity to upstream beats local DRY and local style" is adopted for Shared
files. S2-06 folds into S2-04: `checkSend()` keeps upstream's skeleton and our additions become calls to fenced
helpers.

**Order:** S2-01 → S2-08 → S2-09 → S2-05 → S2-02/03 → S2-07 → S2-04 (largest, after the rest settles)
→ S2-06 (needs a hardware TX regression pass) → S2-10/11.

**Verification:** configure harness + 4 full builds for inert items; for S2-04 a per-function `objdump -d`
comparison of every core object; S2-06 and S2-07 need a bench TX/RX regression (not built; the plan doc was dropped 2026-11-12, LLD 12 §19).


## 12. Pass B log (2026-09-23)

**Done:**
- S2-01: `RadioIncludes.h` → `src/`.
- S2-02: upstream header layout. `Board.h`, `RTC.h`, `Clock.h`, `RNG.h`, `Radio.h` deleted; `RNG::nextInt` moved
  into `Utils.cpp`; `adapters/rng/RNG.cpp` deleted.
- S2-03: `MainBoard` gains upstream's `handleCommand` (the slice-7 seam) and `Utils::isZeroes`. Revised on the
  architect's review: upstream hooks with no meaning here — `MainBoard::loop/onBootComplete/getIRQGpio/
  isPwrMgtInitialised/getWakeLpcompSupported`, `Radio::loop/setCADEnabled/resetAGC` — are deliberately **absent**,
  each with a `// ZEPHCORE: no X` note at upstream's position, so a port that calls one fails to compile rather than
  silently doing nothing (the event loop never polls).
- S2-04: upstream shape for `Mesh.cpp/.h`, `Dispatcher.cpp/.h`, `Packet.cpp/.h`, `MeshCore.h`, `Identity.h`,
  `Utils.h`, `SimpleMeshTables.h`, `StaticPoolPacketManager.cpp/.h`. Pool and dedup table moved to the global
  namespace, like upstream.
- S2-05: `helpers/PacketLog.h`, called from the four roles' log hooks. The TX line is now printed on completion, as
  upstream does.
- S2-06: folded into S2-04. `checkSend()` keeps upstream's skeleton; our gates are `txBudgetAllowsSend()` and
  `onLbtRefused()`.
- S2-07: upstream's ACK length guard. The ZephCore-only zero-hop direct-ACK branch is removed, so zero-hop ACKs are
  deduplicated like upstream.
- S2-08, S2-09 (`LoRaConfig.h` → `helpers/`), S2-10 (narratives condensed while reshaping; the full stories are in
  §13 below), S2-11.
- `MESH_DEBUG_PRINTLN` maps to Zephyr `LOG_DBG` (`MeshCore.h`), so upstream's debug lines stay verbatim and are live
  in debug builds. Files that use it need a log module.
- `.editorconfig` and `CLAUDE.md` carry the Shared-file formatting exception.

**Diff against upstream (lines):**

| File | Before | After |
|---|---|---|
| src/Mesh.cpp | 1443 | 102 |
| src/Dispatcher.cpp | 1139 | 438 |
| src/Packet.cpp | 199 | 44 |
| src/StaticPoolPacketManager.cpp | 341 | 203 |
| include/mesh/MeshCore.h | 136 | 17 |
| include/mesh/Dispatcher.h | 321 | 178 |
| include/mesh/Mesh.h | 302 | 28 |
| include/mesh/Packet.h | 186 | 19 |
| include/mesh/Identity.h | 176 | 46 |
| include/mesh/Utils.h | 119 | 21 |
| include/mesh/SimpleMeshTables.h | 123 | 18 |
| include/mesh/StaticPoolPacketManager.h | 55 | 33 |
| **Total** | **4540** | **1147** |

**Verification**
- **Compile:** 10 builds before and after (a bench script), all passing with no new warnings in our
  code. The set: companion on nRF, ESP32, T1000-E and STM32WL; repeater; room server; observer; uplink repeater; both
  packet-logging variants.
- **Per-function disassembly** (a bench script) over every app object of all 10 builds.
  Every difference falls into one of three groups:
  - intended logic changes:
    - `Mesh::onRecvPacket` (S2-07)
    - `Dispatcher::checkSend/checkRecv/loop/processRecvPacket/sendPacket` (the restructure)
    - the pool (upstream's loop shapes, the `i < 0` check, the `countBefore` sentinel)
    - `createAdvert`'s NULL guard
    - `sendFlood`
  - moved code: the inline `Mesh` constructor, out-of-line `Mesh` virtuals, new no-op upstream virtuals.
  - instruction selection driven by the reordered `Dispatcher` members (`ldr` vs `ldr.w`, split `strd`, operand
    order) in the large role classes.

  No unexplained change.
- **Hardware** (a bench script). Bench: T1000-E and Wio Tracker L1 on the new build, XIAO ESP32-S3 on
  1.17.4 as the reference.
  - Isolated bench channel: 12/12 DMs delivered and ACKed (new↔new, new↔old in both directions, flood → direct).
  - Live mesh via the rooftop repeater: 6/6.
  - Zero receive errors.
  - A control run on the old firmware was equally clean on the channel-matched pair.

**Notes for later slices**
- `NodePrefs.h` repeats the radio defaults as literals, and they disagree with `LoRaConfig.h` (`BANDWIDTH = 62` vs
  `62.5f`). The radio adapter's no-prefs fallback would ask for 62 kHz. → slice 3.
- `RepeaterMesh`/`RoomServerMesh` construct their pool with `*new StaticPoolPacketManager()`: a heap allocation, though
  the object holds no data. → slice 7.
- The TRACE dedup hash covers a 1-byte `path_len` (upstream hashes 2 bytes, since its `path_len` is `uint16_t`). Local
  only, never on air.

## 13. Design notes (moved out of code comments)

- **Computed airtime for the duty budget.** Upstream charges wall-clock send time. Ours has blocking LBT inside
  `startSendRaw()`, a TX-wait watchdog and event-driven completion, so wall-clock measured up to 8x the real airtime in
  the field and drained the budget. LoRa airtime is exact from SF/BW/CR/preamble/length, so it is computed. It is the
  same value the RX side accumulates.
- **`isTxActive()` before `isSendComplete()`.** The radio publishes completion before dropping `isTxActive()`, so
  reading them in that order guarantees a finished transmit is latched when "not active" is seen.
  - Giving up at `outbound_expiry` only once `isTxActive()` is false avoids racing the TX-wait thread, whose timeout
    is `max(TX_TIMEOUT_MS, 2 x airtime + 1 s)`.
  - Abandoning early let a late completion be wiped by the next send, so a packet that went out was counted nowhere.
- **Recovery after RX-busy (4 s until 2026-11-09, now 10 s with no reception ending, §19).** Upstream forces the
  transmit here. ZephCore restarts RX and then tries the
  transmit through the final `isReceiving()` gate and the driver's LBT, so it goes out only if those fresh readings
  are clear; that is enough for a stuck latch, which the restart clears. ZephCore briefly (3441caf) turned it into an
  unbounded defer, which let a node that read "busy" forever stop transmitting and fill its queue. `recoverRxState()`
  runs first because `sx126x_is_receiving()` only clears bits once a grace or deadline has expired, so a stuck driver
  state needs the full RX restart.
- **LBT refusal is not forced.** A busy verdict from the driver's LBT is a true reading; forcing would collide at the
  most contended moment. Refusals escalate instead:
  - warn every 4 s;
  - after 60 s of nothing but refusals, relax CAD one step regardless of `cad.auto`. A hand-tuned `cad.offset -8` on a
    quiet site can mute a node, and a mast node that cannot transmit cannot be talked back down;
  - the relaxed offset persists via `onCadOffsetChanged()`.

  Measured on an XIAO ESP32-S3 with detPeak forced to its floor: 389 consecutive refusals in 100 s before this
  escalation existed.
- **Only an empty queue ends an LBT streak.** A refusal re-queues a backoff ahead (§18), so "nothing due now" happens
  between retries; resetting on it restarted the streak clock forever.
- **Admin duty-cycle exemption.** This is strictly outside EN 300 220, since admin floods still consume airtime. It is
  accepted because an unreachable managed node is worse. Since 2026-12-24 for the node's own packets only (§37).

## 14. Design notes (moved out of code comments, whole tree, 2026-10-06)

**Decay starts on the call that first sees stale traffic (`src/ContentionTracker.cpp`).** When staleness is first
observed, `_last_decay_ms` is armed one full `DECAY_PERIOD_MS` in the past, so the loop below applies a step on that
same call. The old code decayed at once on the first tick that saw staleness. Arming at `now_ms` instead would make
the first check (0 < `DECAY_PERIOD_MS`) break without decaying, which defers the onset by a whole period at every
stale transition, and would let the reset branch starve decay altogether for traffic that goes stale and un-stale
repeatedly. Unsigned wraparound keeps the subtraction exact near zero.

## 15. Upstream sync in 1.17.7 (2026-10-02)

Two changes arrived with the upstream sync `f9d01cf`, both in Shared files and taken verbatim:

- **`MAX_SEARCH_RESULTS` 8 -> 24** (`helpers/BaseChatMesh.h`): up to 24 contacts sharing a one-byte hash are
  considered when a packet's sender is looked up, so a large contact list with colliding hashes no longer loses the
  later ones.
- **`Utils::MACThenDecrypt()` rejects ciphertext that is not block-aligned** (`src/Utils.cpp`): the length after the
  MAC must be a multiple of `CIPHER_BLOCK_SIZE`, checked before the HMAC is computed, so a malformed packet costs no
  cryptography.

## 16. Upstream sync in 1.18.0 (2026-10-15)

Two Shared-file changes, taken verbatim:

- **Direct ACK forwarding is delayed** (`src/Mesh.cpp`, `include/mesh/Mesh.h`, upstream `6df5aaed`). `onRecvPacket()`
  now computes `getDirectRetransmitDelay()` once for every direct packet addressed to this hop and passes it to
  `routeDirectRecvAcks()` and `forwardMultipartDirect(pkt, d)`. A plain ACK went out at 0 before, and leaves at `d`
  now. Inside `routeDirectRecvAcks()` the multi-ACK goes at the delay it is given and each later packet 300 ms after
  it. Before, every multi-ACK added `getDirectRetransmitDelay() + 300`, and the final ACK left at the same moment as
  the last multi-ACK. A forwarded multipart ACK starts at `d + (remaining + 1) * 300`. On our forwarding nodes `d` is
  `computeAdaptiveDirectDelay()` (20 ms + up to 0.25-0.40 of the packet's airtime): repeaters, and companions in
  off-grid mode. The room server never forwards. (Since 2026-11-10 `d` is `computeForwardDelay()`, §21.)
- **Transport code 0 is un-scoped** (`helpers/RegionMap.cpp`, upstream `01f9293b`): `findMatch()` returns the wildcard
  for a packet whose `transport_codes[0]` is 0. `TransportKey::calcTransportCode()` maps 0 to 1, so no Region can
  produce it. Upstream's line does not check the wildcard's `REGION_DENY_FLOOD`, and its hop limit picks
  `flood_max_unscoped` by route type. A code-0 transport flood therefore passed both `region denyf *` and
  `flood.max.unscoped` there. ZephCore keeps the Shared line and decides earlier, in its own code. The new
  `mesh::isUnscopedFlood()` in `helpers/RoutingPolicy.h` covers `ROUTE_TYPE_FLOOD`, and `ROUTE_TYPE_TRANSPORT_FLOOD`
  with code 0. `isFloodHopLimitExceeded()` applies `flood_max_unscoped` to both. The repeater and room server
  `onRecvPacket()` give both the plain-flood treatment: the wildcard deny check, and `recv_pkt_unscoped_flood`, so a
  reply mirrors the request un-scoped. As a result the Shared line is not reached from either role. Host test
  `UNIT-POLICY-003`. No upstream firmware path sends such a packet (the contact share's `{0,0}` is a zero-hop
  TRANSPORT_DIRECT and never reaches `findMatch()`). Upstream closed both gaps after 1.18.0 (`bd882a2a`): §17.

## 17. Upstream sync in 1.18.2 (2026-11-01)

- **Scope 0 now matches upstream** (`helpers/RegionMap.cpp`, upstream `bd882a2a`): `findMatch()` returns the
  wildcard for code 0 only when the wildcard allows the packet under `mask`, else `NULL`; upstream's
  `isFloodHopLimitExceeded()` also applies `flood_max_unscoped` to a code-0 transport flood. That is what ZephCore
  already did through `mesh::isUnscopedFlood()` (§16), so the two trees now agree and the gap noted in §16 is gone.
  The Shared line was taken verbatim; `RoutingPolicy.h` keeps `isUnscopedFlood()` (same result as upstream's extra
  line). Our roles still decide code 0 before `findMatch()`, so the line stays unreached from them.
- **Empty contact slots match nothing** (Shared `helpers/BaseChatMesh.cpp`, `helpers/ContactInfo.h`, upstream
  `060fd219`, verbatim). Details: LLD 06 §16.
- **`sendGroupMessage()` refuses `text_len < 0`** (Shared `helpers/BaseChatMesh.cpp`, upstream `56b5f4e9`, verbatim).
  The clamp `text_len + prefix_len > MAX_TEXT_LEN` passes a negative length, and `memcpy()` then reads it as a huge
  `size_t`. Our companion's `CMD_SEND_CHANNEL_TXT_MSG` handler already refused frames under 8 bytes, so no known
  caller reached it. Host test `UNIT-CHAT-002`.

## 18. Post-busy backoff and LBT counters (2026-11-09)

**What was wrong.** After any busy reading (`isReceiving()`, radio not ready, final gate, LBT refusal) the retry was
upstream's `nextInt(1, 4) * 120`: one of three slots, 120/240/360 ms, unrelated to airtime. Two problems:
- Every neighbour that deferred on the same packet picks from the same three slots. When the packet ends, two of them
  land in one slot with odds 1 in 3; both CAD at the same instant, both read clear (a CAD cannot see a transmission that
  starts with it), and they collide. At SF7/62.5 kHz a typical packet is 275-540 ms, so the 120 ms slot mostly re-hits
  the packet still on air.
- The retry time was only honoured while the radio was still receiving (since the first commit, 8d1823d0; no reason
  recorded). Upstream checks it before anything else. So the moment a received packet ended, every node holding a due
  packet transmitted at once: the same synchronisation, without even the three slots.

**What it does now.**
- `Mesh::getCADFailRetryDelay()` (ZEPHCORE-fenced in the Shared file) returns `lbtBackoffDelayMs()`
  (`include/mesh/LbtBackoff.h`, Zephyr-free): a uniform whole number of slots in `[slot, window]`.
  - **Slot** = `Radio::getLbtSlotMs()`: one LBT CAD (4 symbols) plus 3 ms for the CAD-done → SetTx step and PA ramp,
    rounded up. Two nodes whose CADs start closer than this both read clear, so this is the resolution that matters.
    Fallback 10 ms where the radio cannot say.
  - **Window** = airtime of a 100-byte packet (about a median mesh packet), doubled per consecutive LBT refusal
    (`Dispatcher::lbt_refusals`, reset by any transmit that gets out or an empty queue), at most 4x and 2000 ms (or one
    such packet, if that is already longer). RX-busy deferrals do not widen it: that packet's end is heard.
- `checkSend()` holds every transmit until `next_tx_time` once a deferral set it, even if the channel cleared, as
  upstream does. The final gate and LBT refusals set it too, so a second due packet cannot slip out before the retry.
  Reaching it exactly is allowed (`millisHasNowPassed()` is strict, which would delay the first send after boot).

**Numbers at SF7/62.5 kHz/CR 4/5.** Slot 12 ms; window 398 ms (33 slots, delay 12-396 ms, mean about 204 ms against
the old 240 ms), 796 ms after one refusal, 1592 ms after two or more. Two deferring neighbours share a slot with odds
about 1 in 33 instead of 1 in 3. The windows scale with the preset, since slot and airtime both come from it.

**Not changed.** A CAD busy is still never transmitted over; the 60 s starvation relax and the RX recovery are as
in §13. (Window cap and recovery bound revised the same day, §19.)

**Counters (`get lbt.stats`).** `Dispatcher::formatLbtStatus()` prints the current and longest refusal streak and
`lbt_refusals`, then `LoRaRadio::formatLbtCounters()` the per-attempt outcomes: `clr` (CAD clear, TX started), `busy`
(and its share), `rx`, `err`, `gate` (refused before the driver), `slot`. `rx` counts busy verdicts followed by a
reception (good or CRC error) within one max-length packet + 100 ms; the deadline is set on the mesh thread and taken
by CAS in the RX callback, one reception per verdict. It undercounts real busies (a packet whose preamble was missed
cannot be decoded) and can overcount on a busy site (an unrelated packet arriving in the window), so read it as a
trend, not a truth table. `clear stats` resets all of it (`Dispatcher::resetStats()` → `resetLbtStats()`). It exists
to judge the next step, an 8-symbol LBT CAD, on real sites.

**Open gaps found in the same review (not changed here).**
- The 4 s recovery does not bound everything: a busy reading that survives the RX restart (an `int.thresh` carrier, a
  latch that re-arms at once) re-queues at the final gate, which resets `cad_busy_start`, so the node can loop
  wait-restart-requeue without ever reaching the LBT streak or its escalation.
- `onLbtRefused()` takes every `startSendRaw()` failure (not ready, receiving, previous TX ending, any driver error)
  as an LBT busy, and they all drive the starvation relax. `gate` and `err` now make that visible.
- A CAD that fails to run: SX126x refuses the send (counted as busy), LR11xx/LR20xx transmit anyway.

**Verification.** Host tests `UNIT-DISPATCH-018` (hold after the channel clears), `-019` (only LBT refusals widen
the window, a send resets it), `-020` (`lbt.stats` text, truncation, reset), `UNIT-LBT-001` (window doubling and cap,
every slot reachable, bounds, fallback slot); the existing `UNIT-DISPATCH-001..017` unchanged and passing, also under
ASan/UBSan.

## 19. Retry from the end of the reception (2026-11-09)

**Why.** On the roof (repeater A, SF7/62.5) `get lbt.stats` showed hold-backs of 10.6 s and 12.95 s. The 10.6 s run
(20:28:25-36, LLD 03 §17 lines) was a flood burst: three packets, each repeated by about six neighbours, 17
decoded receptions in 10.5 s (~5 s of airtime) plus corrupt ones. repeater A checked 15 times and met traffic every
time, yet the channel was not continuously busy. The waits were the cause:
- every hold drew a fresh random time *from the check*, not from the end of the packet being heard, so it kept
  landing on the next packet;
- after three LBT refusals the window was 4x (1592 ms), so checks came ~0.8 s apart and gaps of a few hundred ms
  between repeats were slept through (retries of 1272, 1488, 1212, 1392 ms in that run);
- the 4 s recovery counted from the first hold, not from a stuck receiver: it fired mid-burst while packets were
  decoding normally, restarted RX (which can cut a reception) and spent a check.
Dropping the redundant forward (it heard that packet 5 times while waiting) was rejected: no node can know that no
part of the mesh depends on its copy.

**What it does now** (802.11 DCF's idea: count the backoff from the end of the busy period).
- `Radio::getRxEndSeq()` (ZEPHCORE extension, default constant): `LoRaRadio` increments `_rx_end_seq` at the top of
  `rxCallbackStatic()`, for packets and CRC/header errors alike, and an error now also calls the RX callback so the
  mesh thread wakes.
- `checkSend()` snapshots the sequence; a hold-rx/hold-ready deferral, a final-gate re-queue and an LBT refusal all
  call `waitForRxEnd()`. On the next pass where the sequence has moved, the retry is redrawn as
  `getCADFailRetryDelay()` *from now* (the reception's end, plus the mesh wake latency) and logged as `rx-end`. The
  timer drawn at the hold stays as the fallback when no reception follows (a false preamble, an undecodable signal).
- An LBT-refused packet is re-queued **due now**, not at the retry: `next_tx_time` already holds every transmit,
  and a packet scheduled in the future made `checkSend()` return at the empty-queue test, where it could never
  notice a reception end. Since §26 it goes back at the front of the queue, not the end.
- Window: fixed at one 100-byte packet's airtime (398 ms, 33 slots at SF7/62.5), whatever the refusal count
  (`LBT_BACKOFF_MAX_EXP` and the 2 s cap removed; first build of the day doubled to 4x, the next to 2x). Starting at
  the packet's end, the window only has to spread the nodes contending for that gap, and widening it hurt: only the
  node that lost the race widens, so its odds in the next gap halve (simulated, one fresh rival: 24% instead of 48%;
  three: 12% instead of 23%), which is how a loser strings refusals into a long streak. 802.11 widens only after a
  real collision (a missing ACK), which LoRa mesh cannot see. `lbt_refusals` stays for `get lbt.stats` and the
  starvation relax. Window size, simulated per gap (clash = two nodes in one slot / first send): 16 slots 6.3% /
  70 ms for 2 waiting, 12% / 45 ms for 4; 33 slots 3.0% / 138 ms and 6.0% / 86 ms. Counted in ms the expected cost
  is about flat from 12 to 33 slots, but the small windows pay in lost packets, so 33 stays until the `rxend`
  timeline shows the real gaps and contender counts (24 slots is the next step down).
- Field, first minutes: build f (2x window) `max:7169ms` over 9.5 min, against 12954 ms over 34 min for the
  build before (fixed 4x window, timer from the hold).
- Recovery: `getRxStuckDuration()` = max(10 s, 3 x max-packet airtime) replaces `getCADFailMaxDuration()` (4 s,
  kept for the LBT warning interval) in the busy gate, and every reception end resets `cad_busy_start`. It now fires
  only for a receiver that reports "receiving" with nothing completing, i.e. a wedged radio (the driver already
  bounds its own latches by the max-payload deadline). At SF12 a max packet alone outlasted the old 4 s.

**Unchanged.** A CAD busy is never transmitted over; the 60 s starvation relax; the slot (one LBT CAD + 3 ms).

**Watch.** `get lbt.stats` `max` on the roof, and the `rxend` lines (LLD 03 §17) against the attempts: the gap
between an `rxend` and the next `clr`/`busy` is the backoff actually spent.

**Verification.** Host tests `UNIT-DISPATCH-021` (a hold and an LBT refusal both retry one backoff after the
reception ends, not on their timer; the refused packet stays due), `-022` (no recovery while receptions keep ending,
recovery after 10 s without one), `-006` (recovery moved from 4 s to 10 s), `-003` (refused packet re-queued due),
`UNIT-LBT-001` (window 1x/2x).

## 20. Retry from the stamped end, 10-slot window (2026-11-09)

**Measured on the roof with the `rxend` timeline (builds f and g, ~15 min of a flood-heavy evening).** Waits from a
packet's first hold to its transmit: median 2.6-3.1 s on every build since the morning; only the tail moved (longest
23.7 s → 12.9 → 8.9; but g, the fixed 33-slot window, still reached a 10.2 s refusal run in 16 min). Gaps between
consecutive decoded packets (next start = its end − its airtime, minus the previous end; 363 pairs): overlapping 7%,
0-50 ms 21%, 50-100 ms 22%, 100-150 ms 12%, 150-400 ms 23%, longer 15%; median 97 ms. Neighbours (most of the mesh
runs upstream firmware, which sends as soon as its gate opens) take a gap within ~100 ms. repeater A noticed a decoded
packet's end only after processing it (median 46 ms, up to 913 ms; 0 ms after an RX error) and then drew 12-396 ms,
so it won a gap rarely and a held packet sat through 5-10 other packets.

**Changes.**
- `Radio::getLastRxEndMillis()` (ZEPHCORE extension): `LoRaRadio::noteRxEnd()` stores `k_uptime_get_32()` (the
  `MillisecondClock` base) before it bumps the sequence. `checkSend()` counts the retry from that stamp; a missing
  stamp or one over 2 s old means now. The `rx-end` LBT line shows the lag (`rx-end lag=46`).
- Window `LBT_BACKOFF_SLOTS` = 10 slots (120 ms at SF7/62.5), from 33 (one 100-byte packet's airtime), to fit
  inside the measured gaps. Simulated, per gap, polite nodes only (two in one slot clash): 2 waiting 9.5% clash
  (from 3.0%), 4 waiting ~18%. Against nodes that take the gap at once the 33-slot window meant not getting a turn;
  repeater A's CAD still catches anyone who started before its slot, so the added risk is a same-slot start.
- The retry still runs only after the mesh thread has processed the packet; a draw shorter than that processing
  time becomes "at once after processing". Processing after transmitting was not done: it would have skipped the
  duplicate-heard deferral (`extendPendingRetransmit`, since retired) for the packet just received; see
  "Transmitting before processing" below.

**Verification.** `UNIT-DISPATCH-023` (retry from the stamp; a stale stamp counts from now).

**Reactive per-copy delay under test (2026-11-09).** ADR 0007's per-dupe backoff (`extendPendingRetransmit`,
`backoff.multiplier` 0.2) shifts a queued flood forward by 0.2 x airtime from the moment a copy is heard, up to
12 airtimes / 2 s per packet. It was meant to step off the end-of-packet rush when nodes sent the instant the channel
freed. With the random slot wait from the stamped end (above) it works against the design: the shift is the same for
every node that heard that copy (it lines them up), it lands the forward at about end + processing + 0.2 x airtime,
past the 10-slot window and most measured gaps, and it stacks per copy (repeater A hears ~6.5 copies per flood, `get
txdelay` est=6.5). The proactive flood jitter (random, ADR 0007's first mechanism) is what spreads neighbours' first
forwards and stays (replaced by the slot draw on 2026-11-10, §21). Test: repeater A set to `backoff.multiplier 0` at 21:34 UTC (uptime 657 s on build h, stats cleared);
build h with 0.2 before that: `max:7084ms`, busy 86%, 11 min. If waits clearly improve, the reactive delay is retired
from the code (ADR 0007 amended), which also frees the order of processing and transmitting after a reception.

First result (21:24-22:19 UTC, build h): with 0.2 (10 min, 44 held transmits) median wait 2.5 s, p90 5.2 s, max
7.0 s; with 0 (44 min, 100 held) median 2.0 s, p90 4.8 s, max 6.9 s. Not conclusive: traffic halved between the two
stretches (44 → 24 receptions/min), and normalised it did not move: a held packet sat through a median 5.5 vs 5.0
receptions, and repeater A won 9% of post-reception gaps in both. So the per-copy delay was not the main brake. The
remaining wait looks like turn-taking: in a flood burst several neighbours forward the same packet, and a node
waits on average for half of them. Kept at 0 on repeater A for a day-long comparison before retiring it.

Overnight result (2026-11-09 21:34 to 11-10 05:19 UTC, build h, multiplier 0, 7.7 h, same boot). Traffic swung
between 12 and 29 receptions/min per hour (6% of airtime on average). Over the whole stretch, 807 of 900 transmits
were held: median wait 1.96 s, p75 3.0 s, p90 4.7 s. Per hour the median ran from 1.5 s (12 rx/min) to 2.3 s
(29 rx/min). A held packet sat through a median of 5 receptions (mean 6.3). "Win" counts held transmits divided by
(receptions sat through + held transmits): 13.8% overall and 12-16% in every hour. The same measure gives 14.7% for
the 10 minutes on 0.2. In the four busiest 10-minute windows on 0 (44-60 rx/min, which matches the 0.2 stretch's
44): median 2.1 s against 2.5 s, p90 5.5 s against 5.2 s, win 11.9% against 14.7%. So the per-copy delay makes
no measurable difference either way: the RX-end wait already makes the node yield to every copy it hears.
16 holds went over 8 s and the longest took 21.7 s (`get lbt.stats` max:21694ms). These were saturated stretches:
decoded packets every 150-250 ms for 20 s, with two of repeater A's packets queued. The node never sat in a stuck-radio
recover (`recover` 0). Gaps between decoded packets, start of the next minus the end of the previous, 5466 pairs
under 1 s: p10 26 ms, p25 57 ms, median 125 ms. Win rate by the drawn slot falls from 22% at 12 ms and 21% at 24 ms
to 11-14% from 48 ms on: neighbours take most gaps in the first ~50 ms. CAD at o:-1 (FP 2% at the current level);
noise-floor confirm re-reads 134 of 7115 reads (1.9%, from 27% on build d), no below-floor reads.

**Retired (2026-11-10).** Removed from the code: `Mesh::extendPendingRetransmit`, `ContentionTracker`'s
reactive headroom (`getReactiveHeadroom`, `addReactiveExtension`, the per-entry `reactive_added_ms`, the
multiplier), `PacketManager::rescheduleOutbound` (it had no other caller), and `get/set backoff.multiplier`. A heard
duplicate now only counts for the EMA. `NodePrefs::backoff_multiplier` stays in the codec and JSON for downgrades.
ADR 0007 is amended. `UNIT-CONTENTION-003` now checks the flood delay factor curve (0.70 at est 4, under 1.0 when
saturated) instead of the headroom caps. `UNIT-POOL-003` lost its reschedule step.

**Transmitting before processing: considered, not needed (2026-11-10).** The node still processes a received
packet before it may transmit. With the per-dupe deferral gone nothing requires that order any more, so swapping it
was weighed. On build h (overnight, 5297 `rx-end` lines) the lag from the stamped end to the mesh thread noticing it
was: after a decoded packet (4029) median 4 ms, p90 6 ms, p99 99 ms, max 136 ms; after an RX error (1268) median 0 ms,
max 1 ms. Only 190 (4.7%) exceeded the shortest slot (12 ms), so processing seldom eats into the drawn wait. The 46 ms
median in the build f/g measurement above does not hold on build h. Not worth reordering the receive path; reopen
only if a slower role or radio shows lags well past one slot.

## 21. Forwards draw the LBT slot window; the window follows contention (2026-11-10)

**What changed.** `Mesh::computeForwardDelay()` is the delay of every forward, flood or direct, on repeaters, room
servers and companions in off-grid repeat (their `getRetransmitDelay()` and `getDirectRetransmitDelay()`). It is one
`getCADFailRetryDelay()` draw less the time since the stamped end of the last reception
(`Dispatcher::msSinceRxEnd()`, now shared with the retry path of §20), at least 1 ms so the queue always schedules a
wake. A forward is released by the reception that carried it, at the same moment as every node that heard that
reception end with something queued, so it joins the same draw as a retry after a busy CAD. Removed:
`computeAdaptiveFloodDelay()` (20 ms + up to min(5·airtime·factor, 6·airtime, 2 s)), `computeAdaptiveDirectDelay()`
(20 ms + up to 0.25-0.40 airtime), `ContentionTracker::getFloodDelayFactor()` with its constants, and the
`lbt.jitter` A/B switch. Why: the A/B in LLD 03 §19. 91% of transmits met a busy channel and went through the slot
draw anyway, so the jitter only delayed when the node joined the contention; per-hop median 2.58 → 2.09 s, p90 and
RX errors unchanged, nothing dropped.

**Window.** `lbtBackoffSlots(est)` in `include/mesh/LbtBackoff.h`: 2·est + 2 slots, clamped to [10, 64]; 10 until
the EMA has warmed up (4 samples) and while it is 0. `est` is the EMA of copies heard per forward within 10 s
(`ContentionTracker`). Neighbours of one site see about the same value, so they widen together; the window still
never follows this node's own refusals (§20). The fixed 10 of §20 was sized on repeater A's gaps; repeater A's estimate
is 5.9-6.5 (`get txdelay` before the flash, §20), so it now gets about 13-15 slots. With N nodes drawing uniformly from W slots, the chance
that the lowest slot is unique (no tie at the first transmit) and the mean idle slots before it:

| N | W=10 | W=20 | W=40 | W=64 |
|---|---|---|---|---|
| 4 | 81%, 2.5 | 90%, 4.5 | 95%, 8.5 | 97%, 13.3 |
| 7 | 68%, 1.8 | 83%, 3.0 | 91%, 5.5 | 95%, 8.5 |
| 15 | 42%, 1.2 | 67%, 1.8 | 82%, 3.0 | 89%, 4.5 |
| 30 | 15%, 1.0 | 43%, 1.3 | 67%, 1.9 | 78%, 2.6 |
| 40 | 7%, 1.0 | 31%, 1.1 | 58%, 1.6 | 72%, 2.1 |

A fixed 10 fails on a hilltop with 20-40 contenders: most gaps would start with a tie. There a wide window costs
little, because someone almost always draws an early slot; where few contend, a wide window is only idle time. So
the window follows the count. repeater A has about 7 contenders per gap (from its 14% win rate) at est 5.9-6.5, so
contenders ≈ est + 1 and 2·est + 2 ≈ 2 × contenders, which keeps ties near one gap in four. The cap (64 × 12 ms = 768 ms at SF7/62.5 kHz) bounds a node's own draw. A tie costs one airtime: CAD makes
every other contender wait for it. Not measured on a dense site; repeater A measured the 15-slot case (below).

**Bounds.** Earliest transmit after a reception: one slot after its end (12 ms here), then CAD. There is no upper
bound by design: each busy reading waits for that reception to end (one packet airtime, 180-460 ms on repeater A) and
draws again, and the node never transmits over traffic it hears. The safety nets are unchanged: a 4 s refusal streak
warns, 60 s of nothing but refusals relaxes CAD one step (`getTxStarvationDuration()`), and 10 s of "receiving"
without a reception ending recovers the radio (`getRxStuckDuration()`). Measured on repeater A: longest refusal streak
19.6 s and longest per-hop delay 20.2 s, both in one burst of group-channel messages (below).

**Not changed.** The repeater's discover response keeps upstream's spread, 4 × rand(0, 2.5 airtimes) (txdelay
0.5): every repeater in range answers the same request at once, a contention the forward window is not sized for.
Companion-originated floods keep `getInitialFloodJitter()` (20-150 ms). `get txdelay` replies
`> slots (est=<EMA> win=<slots>)`. Tests: `UNIT-CONTENTION-003` checks the window sizing instead of the factor curve;
`UNIT-CONTENTION-004` no longer reads the factor. Two stale comments corrected: `lbt_refusals` does not size the
window (it is only `ref=` on LBT lines).

(On SX126x the CAD behind these slots ran 16 symbols, about 33 ms at SF7/62.5 kHz, until build 20261110f; the slot
was shorter than the CAD. LLD 03 §20 has the fix and a 4/8/16 trial: 4 symbols, the default, is fastest.)

**Confirmation run (2026-11-10, build 20261110e).** repeater A, 14:47-15:51 UTC after the flash; `get txdelay`
at the end read est 6.8, win 15, and the slot draws (`d` median 81 ms against 60 ms in the A/B's 10 slots) agree.
294 floods forwarded, no direct packet. The hour was busier than the A/B: 48 receptions/min against 27 in the slot
blocks and 34 in the jitter blocks, so the raw per-hop median (2.40 s, p75 3.6 s, p90 6.0 s) is not comparable.
Median per-hop delay (ms) by receptions within ±60 s of the transmit :

| receptions in ±60 s | A/B `slots` (10) | A/B `adaptive` | 20261110e (15) |
|---|---|---|---|
| under 60 | 1918 (n 59) | 2608 (43) | 2170 (42) |
| 60-89 | 1762 (66) | 2434 (71) | 2099 (59) |
| 90-119 | 2477 (31) | 2471 (53) | 2132 (30) |
| 120 and more | - | 3168 (31) | 2545 (163) |

Per reception heard during the wait, 368 ms against 439 (slots) and 480 (adaptive). With at most two receptions in
the wait the median was 118 ms against 94 ms: the wider window costs about two slots when the channel is quiet.
First-CAD clear 27%, CAD busy 75%, RX errors 22% (A/B: 29%, 80%, 22%). Nothing dropped: four `final` re-queues, all
sent 0.2-1.5 s later. The slowest forwards (10-20 s) came in two bursts of group-channel messages, 15:43-15:45 and
15:49; in 21 s around 15:49 repeater A heard 35 packets (11 s of decoded airtime) and 11 failed receptions, so the
waits were occupied channel, not backoff. Result: unified forwards with the contention-sized window hold the slot-mode
delay at nearly twice the traffic, with no rise in collisions repeater A hears.

## 22. Audit 04 fixes: transmit hold, budget refill, contention decay (2026-11-12)

Findings and proofs: the maintainer's audit notes.

**Transmit hold (`Dispatcher`).** `next_tx_time` was compared as a signed 32-bit difference but written only on
a deferral (§18), never on a transmit that went out at the first try; upstream writes it after every transmit, and
that block went away with the percentage budget. A stamp older than 2^31 ms (24.86 days) read as "ahead", so every
transmit was held until the stamp was 2^32 ms old. A node that had not deferred for 24.9 days went silent, filled
its 32-packet pool and then dropped receptions too. Now `tx_hold` says whether `next_tx_time` is a live hold.
`holdTxUntil()` is the only writer after `begin()`; `checkSend()` ends the hold on any pass once its time is
reached, before the empty-queue return, so the stamp is never compared when it is old. Rejected: refreshing the
stamp on every transmit (as upstream), which still goes stale on a node that sends nothing for 24.9 days.
Host test `UNIT-DISPATCH-024`.

**Budget refill (`Dispatcher::updateTxBudget()`).** `elapsed * duty_pct` was a 32-bit product: it wrapped after
2^32 / pct ms without a refill (4.97 days at 10 %, 11.9 hours at 100 %), giving an arbitrary refill. And each
refill dropped the remainder of the division by 100 (up to 0.99 ms per call), which under-filled by up to 5 % at
10 % while a held packet woke the loop every ~100 ms. Now an `elapsed` of a whole window or more fills the budget;
otherwise the product is 64-bit and the remainder is kept in `tx_budget_frac` (hundredths of a ms) for the next
call, so the refill is exact at any call rate and any percentage. A first version advanced `last_budget_update`
by the time the refill accounted for, rounded up; that lost up to pct/100 ms per call (10 % instead of 11 % at
10 ms calls) and was replaced the same day. Host test `UNIT-DISPATCH-025`.

**Contention decay (`ContentionTracker::tick()`).** The stale decay subtracted `ema >> 3`, which is 0 below 8, so
the estimate stuck at 7/256 and `msUntilNextTick()` kept reporting a 5 s deadline for the rest of the uptime: an
idle node woke every 5 s instead of every 15 s (the noise-floor sample). The step is now at least 1, so the value
reaches 0 about 35 s after it drops under 8 and the tracker reports `MAINTENANCE_IDLE`. The window sizing is
unaffected (anything under 4 copies gives the 10-slot minimum). Host test `UNIT-CONTENTION-005`.

**Duty percentage.** `zcDutyCyclePercent()` (`helpers/NodePrefs.h`) replaces the three copies of
`(uint8_t)(100 / (af + 1) + 0.5)` in the roles. It never returns 0, which the Dispatcher reads as "no limit".
With the airtime factor bounded to 0-9 by every setter (LLD 06 §20) this is a second line, not the first.
Host test `UNIT-LORATIME-007`.

**TRACE with a partial hash entry (`Mesh::onRecvPacket()`, Shared file, fenced).** The forward test compared
`1 << path_sz` bytes at the next entry with only `offset < len` checked, so a hash list ending in a partial
entry was compared against bytes past `payload_len`. Such a packet is now released. A well-formed TRACE always
carries whole entries, so nothing valid changes. Host test `UNIT-CHAT-003` (fails without the branch). Upstream
has the same line.

**Verification.** Host tests 167 of 167, also under ASan/UBSan; builds of rak4631 repeater, rak4631 room server
and t1000_e companion. Not run on hardware: the 24.9-day case cannot be reached on a bench, the test drives the
clock.

## 23. A path return's extra type is checked (2026-11-13)

`Mesh::onRecvPacket` (Shared file, one `// ZEPHCORE:` fence), after the inner path: the byte that follows it
must be `PAYLOAD_TYPE_RESPONSE` (1), `PAYLOAD_TYPE_ACK` (3) or the 0xFF filler, the three values
`createPathReturn` writes there, as upstream does. Anything else is dropped like a bad `path_len`, before
`onPeerPathRecv`, and the whole byte is compared, not the low nibble the parser keeps.

- **Upstream.** The upper four bits of that byte are "reserved for future use" upstream. If upstream starts
  setting them, this check refuses those path returns and no path is learned from such a peer: check it when
  porting anything that touches `createPathReturn`.
- **Verified** on a repeater, a room server and two companions: all three extra types are accepted, and paths
  are learned by flood and used direct as before.

## 24. Small-order public keys are refused (2026-11-15)

- **Why.** Monocypher's check is cofactored, so a public key of small order (order 1, 2, 4 or 8; the
  all-zero key is one) has no private key and must never verify. The all-zero key is also the empty-slot
  sentinel of `ContactInfo::isEmptySlot`.
- **What.** `Identity::verify` (`src/Identity.cpp`, not a Shared file) refuses a public key of order 1, 2, 4 or 8
  before the signature check. The test is Monocypher's `crypto_eddsa_check_equation` with R = the key, S = 0 and
  h = 0, which reduces to `[8](-A) == 0`; zero scalars keep its ladder to two steps, so the cost is two point
  decodes and a few additions on top of a verify. It covers non-canonical encodings and either sign bit without a
  table. One place covers every signed path: adverts, signed messages, anything else that calls `verify`.
- **What it leaves.** No such key has a known private key, so no real node is refused. ECDH (`calcSharedSecret`)
  is unchanged: a contact the app writes with a small-order key still gets a predictable shared secret, but such a
  contact is no longer created from the air. Mixed-order keys (a valid key plus a small-order component) still
  verify, as in RFC 8032; the cofactored equation ignores the component.
- **Tests.** `UNIT-IDENTITY-006`, `UNIT-IDENTITY-007` (libsodium's small-order encodings; a real RFC 8032
  signature still verifies), `UNIT-CHAT-004` (zero-key adverts through `BaseChatMesh`: no contact, no relay).

## 25. Small-order peer keys are refused for key exchange (2026-11-15)

Follow-up to §24, after a pass over libsodium's checks.

- **Why.** With a small-order peer key, `calcSharedSecret` returns 32 zero bytes for every private key
  (libsodium's `crypto_scalarmult` refuses that result).
- **What.** `Identity::isSmallOrder()` (fenced in the Shared `Identity.h`; it is §24's check, now public) is
  refused at every entry of an untrusted peer key:
  - `Mesh::onRecvPacket` `ANON_REQ` (Shared, fenced): the packet is treated like one that fails the MAC, before key
    exchange and decryption; it is still routed onward as before.
  - `ClientACL::applyPermissions` (Shared, fenced): `setperm` with such a key fails (`Err - invalid params`).
  - `CompanionMesh::handleCmdAddUpdateContact` and `handleCmdSendAnonReq`: `ERR_ILLEGAL_ARG`. The anon request with
    the all-zero key also took a transient slot that the lookup straight after it skipped (the empty-slot
    sentinel), so each such command leaked an anon slot.
  - `KissModem::handleKeyExchange` (Shared, fenced): `InvalidParam`.
- **What it leaves.** Contacts and ACL entries already on flash with such a key are loaded as before (none can be
  created from the air since §24; only the app or `setperm` could have written one). `calcSharedSecret` itself
  still returns the zero secret; the guard is at the callers, so the Shared call sites keep upstream's shape.
- **Not borrowed, and why.** Cofactorless verification: torsion added to R of a real signature changes h, so it
  fails (host probe on the RFC 8032 vector, R + the order-2 point); no malleability to close. Rejecting
  non-canonical key encodings: only y < 19 has a second encoding, and those keys are small-order (refused) or have
  no known private key. S < L, constant-time MAC compare (`constantTimeEqual`) and wiping are already in place.
- **Tests.** `UNIT-IDENTITY-008` (the five canonical small-order keys flagged and give a zero secret; the RFC keys
  are not flagged), `UNIT-CHAT-005` (zero-key ANON_REQ never reaches decryption; a real key does, as control),
  `UNIT-KISS-009` (zero key → InvalidParam; a real key answered). With the Mesh and KISS guards taken out, CHAT-005
  and KISS-009 fail; with them the suite is 165 of 165 under ASan/UBSan. `ClientACL.cpp` and `CompanionMesh.cpp`
  are not in the host build: those two guards have no test and no firmware build has compiled them.

## 26. A refused packet keeps its place in the queue (2026-11-19)

Not committed when written.

- **Why.** `StaticPoolPacketManager::get()` takes the due packet with the lowest priority number and, among equals,
  the lowest table index, which is the oldest added. A packet that `checkSend()` took and could not send (LBT
  refusal, or the final RX gate) was put back with `queueOutbound()`, which appends: it went behind every
  equal-priority packet, including ones queued while it waited. The next attempt, one backoff later, usually found
  the channel clear and sent the other packet. Roof diagsink, 2026-11-16T12 to 11-19T20 (80 h,
  a local script): when an equal-priority packet was already due at the refusal, the
  refused one lost its place almost every time, repeater A 299 of 305, repeater B 260 of 267, repeater C 32 of 32, about 95 a
  day on repeater A, 94-97% of them to a single overtaker. Each loss cost the refused packet about one airtime plus
  one backoff and the overtaker gained the same; throughput was unchanged, but the order worked against the packets
  that had waited longest (5 of 19 CAD waits of 15 s or more on repeater A, 8 of 24 on repeater B, had lost their place).
  Upstream drops a refused packet, so it has no such case.
- **What.** `PacketManager::requeueOutbound()` (fenced in the Shared `Dispatcher.h`; the default calls
  `queueOutbound()`) and its `StaticPoolPacketManager` override (Shared, fenced), which inserts at index 0. Both
  re-queue sites in `Dispatcher` use it: `onLbtRefused()` and the final gate in `checkSend()`. The packet had been
  picked over every due equal-priority packet, so the front gives it that place back; priority still comes first,
  so a more important packet that becomes due meanwhile still goes before it. There is always room, since the packet
  was just removed and nothing is queued in between; if the queue were full anyway, the normal `queueOutbound()`
  eviction applies.
- **Third site (2026-12-22).** `loop()` uses it for a packet the radio accepted and then failed to send, once per
  packet (`_zc_tx_retried`); LLD 03 §38. Other packets may have been queued during the transmit, so a full queue can
  evict here.
- **Side effects.** Among equal priorities the front slot is also the last one `findLowestPriority()` evicts (it
  takes the highest index among the worst), so a refused packet is no longer the first eviction candidate of its
  priority when the queue is full. A packet first queued with a longer delay and an earlier table index, not yet due
  at the refusal, now goes after the refused one; before, it went first. Orders of sends only; no packet is added or
  dropped.
- **Relation to `cad.ceiling`** (proposed, not implemented): the ceiling counts from a packet's first refusal, and
  keeping that packet first among its equals means it is the one the ceiling reaches.
- **Tests.** `UNIT-POOL-005` (front insert, priority still beats position), `UNIT-DISPATCH-026` (two equal-priority
  packets, the first refused by the driver or held at the final gate, still goes out first). With the two call
  sites back on `queueOutbound()`, DISPATCH-026 fails; with them the suite is 168 of 168 under ASan/UBSan. No
  firmware build, nothing on hardware.

## 27. `cad.ceiling`: a long-deferred packet is sent without LBT (2026-11-19)

Not committed when written. Amends ADR 0006 (layer 4: a CAD busy was never transmitted over).

- **Why.** A packet the LBT CAD keeps refusing used to wait as long as the refusals lasted; only the 60 s
  starvation relax (one CAD step less sensitive) bounded it. After about 20 s the destination's app has timed out,
  so a later send spends airtime for nothing. Upstream MeshCore forces after 4 s of *unbroken* busy
  (`getCADFailMaxDuration`, the busy check before the packet is dequeued; a clear check resets it). Roof diagsink,
  2026-11-16T12 to 11-19T20 (80 h, about 18k transmits per node, a local script), first
  CAD busy to transmit per packet: repeater A p99 9.3 s, p99.9 16.8 s, max 23.8 s; repeater B p99 9.6 s, p99.9 19.9 s, max
  30.9 s; repeater C max 7.3 s. Packets per day at or over a ceiling: 5 s 206 / 233 / 1.2, 10 s 26 / 30 / 0, 15 s 5.7 /
  7.2 / 0, 20 s 0.9 / 3.3 / 0. The long holds were flood TXT/REQ/PATH/ANON_REQ in bursts that hit repeater A and
  repeater B within seconds (mesh-wide), so a forced send lands in a busy channel; ACKs never waited over 9.3 s. 15 s
  keeps the forced sends to a handful a day and still beats the app timeout.
- **What.**
  - `get/set cad.ceiling <5-59>` seconds, default 15, no off (`NodePrefs::cad_ceiling`, prefs.json `zc.cad_ceil`;
    an out-of-range stored value becomes 15, not a boundary). Read per transmit, so a set applies at once.
  - `Packet::_zc_lbt_since` (fenced in the Shared `Packet.h`, all builds; 4 bytes per packet): uptime ms of the
    packet's first LBT refusal or final-gate deferral, 0 = none. `stampQueued()` clears it at both first-queue
    sites; re-queues keep it.
  - `checkSend()`: once `now - _zc_lbt_since >= getLbtCeilingMs()` the attempt goes through
    `Radio::startSendRawNoLbt()` (default: `startSendRaw()`). Everything before the driver still applies: the
    transmit hold after a reception, the RX-busy gate, the final gate and the radio's own gates (`isReceiving()`,
    not ready, previous TX ending). A reception in progress therefore still defers it, which costs at most one
    packet and avoids destroying a packet the node is receiving. The duty-cycle budget is never bypassed.
  - The roles return `cad_ceiling * 1000` from `getLbtCeilingMs()` (repeater, room server, companion). The base
    `Dispatcher` returns 0, no ceiling: the observer does not transmit, and the KISS modem has its own CSMA bound
    and does not use the Dispatcher.
  - Logged as an `LBT ... ceiling` line (LBT-logging builds) and a `LOG_WRN`; counted as `ceil:` in
    `get lbt.stats`, reset by `clear stats`. The radio's `clr` counter does not count it.
- **The refusal streak.** A forced send does not end the LBT streak (`lbt_busy_start`, `lbt_refusals`); only a send
  after a clear CAD, or an empty queue, does. While the queue keeps refused packets the 60 s starvation relax
  still fires, so an over-sensitive detector still gets relaxed. With sparse traffic each packet forces at the
  ceiling and the queue empties in between, so the relax does not fire there. The adaptive CAD (`cad.auto`,
  `cad.busycap`) is what corrects that case. No relax happened in the 80 h above.
- **Order.** With §26 the refused packet stays first among its equals, so the packet nearest the ceiling is the one
  sent next.
- **Radio side.** LLD 03 §29.
- **Tests.** `UNIT-DISPATCH-027`: refusals before the ceiling stay on LBT; at 1000 ms the send goes without it, the
  streak (`ref:10`) survives, `ceil:1`; a new packet starts its own clock; a clear send ends the streak; with no
  ceiling nothing is forced over 5 s. `UNIT-DISPATCH-020` expects the new `ceil:` field. `UNIT-PJSON-001/-002/-003`:
  the key round-trips, is 15 when absent, and 200 becomes 15. Suite 169 of 169 under ASan/UBSan. `LoRaRadio`,
  `CommonCLI` and the role classes are not in the host build (firmware compile check below).
- **Field (2026-11-20).** repeater A, 22 h, 4525 sends: 7 forced (7.6 a day against the 5.7 predicted), at 15.1 to
  17.8 s after the first refusal; the overshoot is the wait to reach the head of the queue again. Total queue time
  still reached 30.2 s for one packet: refused once, 0.1 s before it went out, it spent the 30 s before that
  behind other packets while the node was receiving (295 `hold-rx` lines, 7 other sends). The ceiling counts from
  the first refusal by design, so that wait is outside it. 25 of the 4525 waited 15 s or more in total, 8 waited
  20 s or more.

## 28. Send-queue state on the LBT lines (2026-11-20)

Not committed when written.

- **Why.** The queue could only be rebuilt afterwards from the `clr` lines (`q=` gives each sent packet's queue
  time; a local script). That misses every packet that never got sent, and the pool
  warnings are `LOG_WRN`, which packet-logging builds compile out (`CONFIG_LOG=n`). The 30.2 s wait in §27 could
  only be explained by replaying the hold lines around it.
- **What.** Every LBT line (LBT-logging builds only) ends with `qn=<packets in the send queue> qa=<ms since the
  oldest of them was first queued, 0 = empty> free=<unused pool slots> pfail=<allocations since boot that found
  the pool empty>`. The packet on the line is not in `qn`/`qa` (it was just dequeued; its own wait is `q=`). `qa`
  uses `Packet::_zc_queued_ms`, so like `q=` it counts from the first queueing, scheduled delay included.
  `packet_log_lbt()` walks the queue (at most 32 entries) on the mesh thread, the only thread that touches it.
  While anything is queued, hold and refusal lines come several times a second, so the queue is sampled densely
  exactly when it is not empty.
- **Losses.** Pool and send queue both hold 32 and every queued packet comes from the pool, so the queue can never
  be full: the `queueOutbound()` FULL branches (evict or drop) are unreachable. A packet is lost when `allocNew()`
  finds the pool empty: a received packet dropped in `checkRecv()`, or a send whose `obtainNewPacket()` fails
  (`ERR_EVENT_FULL`). `StaticPoolPacketManager` counts those misses (`PacketManager::getAllocFails()`, fenced,
  default 0) for `pfail`; `free` shows how close the pool runs.
- **Tests.** `UNIT-POOL-006`: allocations from an empty pool are counted, successful ones are not. Suite 170 of 170
  under ASan/UBSan. The log line itself is firmware-only (`PacketLog.h` is not in the host build).

## 29. A flood ACK re-sends the return path again (2026-11-23, upstream `d27a8bc1` #3903)

Not committed when written.

- **Bug.** `BaseChatMesh::onAckRecv()` called `markDoNotRetransmit()` before testing `isRouteFlood()`. The mark sets
  the header to `0xFF`, whose route bits read as `ROUTE_TYPE_TRANSPORT_DIRECT`, so the test was always false and
  `handleReturnPathRetry()` never ran: a contact that still answered by flood although we held a path to it never
  got the reciprocal path again. Inherited from upstream; ours had the same order.
- **Fix.** Upstream's: the mark moves after the test (Shared file, upstream text, no fence). Upstream's
  `handleReturnPathRetry()` is unchanged: a direct PATH return 3 s later, once per such ACK. The room server's
  `onAckRecv()` has no flood branch and is unaffected.
- **Effect.** A companion now sends that PATH packet for each flood ACK from a contact it has a path to, which
  until now no node did, here or upstream.
- **Tests.** `UNIT-CHAT-006`: flood and transport-flood ACKs with a known path retry once; no path, or a direct ACK,
  does not; every matched ACK is marked. Fails on the old order. Suite 171 of 171 under ASan/UBSan. Not built or run
  on hardware in this pass.

## 30. Twin guard: a damaged copy of a forwarded flood is not flooded again (2026-11-25, ADR 0014)

Not committed when written. Design, data and the rejected options: the maintainer's notes; the hunt:
the maintainer's notes, LLD 03 §15.

- **Cause.** The LoRa payload CRC is CRC-16 over every payload byte but the last two, XORed with those two
  (gr-lora_sdr `lib/crc_verif_impl.cc` 120-123). A decode error in the last two bytes passes whenever the matching
  CRC bits flip too, so a radio reports some damaged frames as good. Our data (2026-11-09..25): 66% of changed bytes
  are the payload's last byte, 18% the second-to-last, mostly 1-2 bits; 21 receptions logged altered by repeater A,
  repeater B or repeater C while another station logged the same transmission intact, all with CRC enforced (`62d506f`); median
  SNR -4 to -9 dB, and the next frame started before 7 of the 21 ended (0.47 expected at that SNR). A changed payload
  is a new packet hash, so every repeater floods the damaged copy again. On the UK mesh damaged re-floods were
  12-13% of airtime (MeshOS Repeater 1.6.2 post, 2026-10-29), which ships a similar key-less guard.
- **Rule** (`helpers/TwinGuard.{h,cpp}`, repeater only). A flood of type REQ, RESPONSE, TXT_MSG, GRP_TXT, GRP_DATA,
  ANON_REQ or PATH that passed every other forward check is not forwarded when a payload this node forwarded in the
  last 60 s has the same type and length, the same bytes up to its last 20, differs in 1 to 24 bits within those 20,
  and was received at least twice on paths without this node's hash. Otherwise it is forwarded and remembered, in a
  ring of 16 (about 510 bytes, `RepeaterShared`; the memory layout is below, "Memory").
- **Why these numbers.** Same-type, same-length flood pairs within 180 s: 9,706 at 1-24 bits (damage, 93% only in the
  last two bytes), then a gap; genuine near pairs are retries to the same destination, which differ in the MAC and
  one AES block (about 144 random bits, mean 72), the closest seen 41-60. Twins came a median 5-6 s after the
  original, 99% within 30 s, and matched one of the 5 newest forwards 99% of the time (never past 22). "Received
  twice" keeps a node that forwarded its own damaged first copy (heard once) from refusing the genuine one; echoes
  through this node do not count. ADVERT is left out: a damaged one fails its signature check already.
- **Hooks** (`app/RepeaterMesh.cpp`). `filterRecvFloodPacket()` sees every flood reception before the duplicate table
  and adds support for an exact copy (`TwinGuard::noteReception()`). `allowPacketForward()` asks
  `TwinGuard::twinBits()` after the list filter and before the request limiter, so a refused twin spends no limiter
  budget; on its final `true` it records the forward. A refused twin is still marked seen and still delivered to
  this node's own handlers; only the forward is skipped. "Forward once" holds: the packet already went out from this
  node, and only a second, damaged copy of it is not sent.
- **Setting and output.** `twin.guard` (prefs.json `zc.twin`, default on; `set twin.guard on|off|default`);
  `get twin.guard` gives the state and the twins refused since boot or `clear stats`. Packet-logging builds print
  `TWIN t=<uptime ms> hash=<16 hex> type= len= bits=` for each refusal (starts with `TWIN `, no `U: ` or `-> `).
- **Replay** of the station logs (Nov 9-25) through the rule: repeater A 6,819 twins refused (431 a day, about 10% of
  its distinct forwards), repeater B 4,773, repeater C 2,938. On the Public channel, whose key is public so the MAC is ground
  truth, every refused twin failed its MAC (23, 14 and 7) and no genuine message was refused.
- **Not covered.** Copies whose length changed (another frame glued on, or a path hop lost), damage that reached
  this node before any intact copy and was heard twice, and (since 2026-12-16) damage further than 20 bytes from the
  end of the payload.
- **Memory (2026-12-16).** A slot no longer holds the whole payload (192 bytes a slot, about 3 KB; with it the
  LoRa-E5 repeater was at 97.7% static RAM). It holds a CRC-32 (Zephyr `crc32_ieee`, so the repeater and forwarder
  roles select `CONFIG_CRC`) of the payload up to its last 20 bytes, and those 20 bytes: 32 bytes a slot, 512 for the
  ring. A twin must match the CRC exactly and differ by 1 to 24 bits within the 20 bytes; a payload of 20 bytes or less
  is compared whole. LoRa-E5 repeater after the change: `repeater_shared` 2,560 bytes smaller, static RAM 93.7%, code
  +340 bytes. Replay of the same archives (repeater A 15.8 days, repeater B 11.0, repeater C 9.1; own hash taken from echoes two hops
  longer than the first copy; scratch script, not kept): 72% of twins changed only the last byte, 93-94% only the last
  two, 97.1-97.4% only the last 16, 98.6-98.8% the last 32. Refusals kept, as a share of the whole-payload compare, by
  tail length: 16 bytes 97.4-97.6%, 20 bytes 98.0-98.4%, 24 bytes 98.2-98.5%, 32 bytes 98.6-98.9%; none was a genuine
  Public message. 20 bytes takes most of the gain over 16 for half the extra RAM of 24 (a 16-byte build ran on
  repeater A, repeater C and repeater D from 2026-12-16 08:15 UTC). Ring depth needed with a 60 s window: the newest 4 forwards
  97.8-98.4%, the newest 8 99.9-100%, deepest 8-14 (8 whole-payload slots, 1.5 KB, would have kept everything; the
  smaller layout was chosen). A genuine retry differs in the MAC and an AES block: where they lie before the tail the
  CRC keeps it apart, otherwise the 24-bit limit does, as it did for the whole payload (closest retry pair seen 41
  bits). The lost 2% are copies damaged before the tail, which are flooded on as before. Upstream has no CRC-32
  helper; a port would use its own or a truncated SHA-256.
- **Tests.** `UNIT-TWIN-001..008` (a real pair from the logs, support, echoes, window across an uptime wrap, 0/24/25
  bits, types and routes, ring wrap, 2,000 retry-shaped pairs all over 24 bits apart, tail edge, changed head, short
  payloads); `UNIT-PJSON-002/003` for the key. The host build compiles a copy of Zephyr's `crc32_ieee`
  (`tests/support/crc32_ieee.c`), since CI does not fetch Zephyr. Suite 292 of 292 under ASan/UBSan (2026-12-16).

## 31. Failed peer datagrams are budgeted per source hash (2026-11-30)

`mesh::MacFailThrottle` (`include/mesh/MacFailThrottle.h`, held by `Mesh`). In `Mesh::onRecvPacket`, a PATH,
REQ, RESPONSE or TXT_MSG addressed to this node whose source hash matches at least one peer, but which no peer
accepts (no MAC verifies, or a PATH that verifies is then refused), counts against that source hash. A hash with
4 such datagrams in the current 5-minute window is not decrypted until the window ends: the peer search is
skipped and the packet is forwarded as usual. 4 is the servers' failed-login budget; 5 minutes is far past any
app timeout, so a blocked genuine message fails in the app and is sent again later. ANON_REQ and group channels
are not counted. Cost: 256 bytes of counters and a 4-byte window start in every `Mesh`. Tests `UNIT-CHAT-007`,
`UNIT-CHAT-008`.

## 32. TRACE revisits capped (2026-12-07, public `dev`)

The duplicate hash of a TRACE includes `path_len`, on purpose, so a node can be visited again on the way back. A
hash list alternating two neighbouring repeaters therefore bounced up to about 63 times (about 25 s of airtime for
0.3 s injected at SF7/62.5 kHz). `Mesh::onRecvPacket` (Shared, fenced) does not forward a TRACE whose list names
this node's hash (at the packet's entry size) more than `TRACE_MAX_VISITS` = 4 times (`traceVisitsOk()`). Why 4
and not 2: the list comes from the app as given (`CMD_SEND_TRACE_PATH`), and with 1-byte hashes another repeater
sharing our first byte counts as us, so a cap of 2 would refuse a normal 5-hop out-and-back trace at about 2% of
nodes. Two repeaters now manage about 8 transmissions, a chain of n about 4n. No state; at most 175 compares.
`UNIT-CHAT-010` (4 visits forwarded, 5 and 30 not; fails with the cap at 100).

## 33. Flooded ACKs and path returns forward at priority 0 (2026-12-07, public `dev`)

`Mesh::routeRecvPacket` (Shared, fenced) queues a forwarded flood at its hop count, so the queue
(`PacketQueue::get`: lowest number among packets already due, oldest first among equals) sends floods from closer
sources first. A forwarded flood of type ACK or PATH is now queued at 0, the priority of direct traffic. Its forward
delay (`getRetransmitDelay`, the contention window) is unchanged, so its copies still spread over the window, and
every flood is still forwarded once. The user's reasoning: after a channel-busy hold of several seconds (`cad.ceiling`
up to 59 s) a repeater has a backlog that becomes due at once; a hop-4 ACK used to wait behind every hop-1..3 channel
message and advert in it, each 0.3-0.6 s of airtime plus another channel check, and arrived after the sending app's
flood wait (5.3 s at SF7/62.5/CR8) had run out. ACKs and path returns are a small share of flood traffic, so they
cannot starve the rest. Origin priorities (`sendFlood`: PATH 2, ADVERT 3, else 1) are unchanged; a companion's queue
is rarely backlogged. Test UNIT-CHAT-012 (a flooded TXT at 4, ACK and PATH at 0; fails with the rule disabled). Not
measured on air: an `lbt_logging` build shows the queue depth per transmit if the backlog needs quantifying.

## 34. Replies a node originates are queued without a fixed delay (2026-12-16)

Every fixed reply delay is 0 in every role: `TXT_ACK_DELAY` (upstream 200 ms), `SERVER_RESPONSE_DELAY` (300 ms),
`CLI_REPLY_DELAY_MILLIS` (600 ms, sensor 1000 ms) and the reciprocal path return in `Mesh::onRecvPacket` (500 ms).
Defined in `BaseChatMesh.cpp`, `SensorMesh.cpp`, `Mesh.cpp` (Shared, fenced), `RepeaterMesh.cpp`,
`RoomServerMesh.{h,cpp}`. ZephCore up to 1.19.1 had upstream's values. None of them did channel-access work: the packet
still passes every gate in `Dispatcher::checkSend()` (receiving, busy hold, duty budget, LBT/CAD with re-queue), and a
fixed value is tied neither to the preset (a 6-byte ACK is tens of ms at SF7/BW250 and hundreds at SF11/BW62.5) nor to
the flood's re-forward window (`getRetransmitDelay`, the contention window), which a 200-500 ms reply lands in the
middle of. At 0 the reply usually leaves before that wave starts. A zero-delay send still wakes the loop
(`Dispatcher::sendPacket` calls `notifyTxQueued` for 0).

Order is kept by the queue, not by time. Where an ACK precedes a CLI reply (repeater and room server, plain texts), both
take the same route (`out_path_len` known: direct, priority 0; unknown: flood, priority 1; server roles add no flood
jitter), the reply is queued after the last ACK copy at the same scheduled time or later, and `PacketQueue::get` takes
the oldest among equal priorities; an LBT refusal re-queues the ACK ahead of its peers (`requeueOutbound`, §26). Pinned
by UNIT-POOL-002 and UNIT-POOL-005. The room server's reply goes at the last ACK copy's delay (0, or 300 with
multi-ACK). Companion and sensor CLI replies have no ACK before them. Kept: the 300 ms multi-ACK spacing (two copies
should not share one interference burst), the room server's `PUSH_NOTIFY_DELAY_MILLIS` after login and the 3 s
return-path retry in `BaseChatMesh::handleReturnPathRetry`. Not yet measured on air: planned A/B with DMs (ACK
delivery and round-trip time), plus the LBT lines for replies deferred right after delivery.

## 35. Frozen backoff: a busy channel pauses the count, it does not restart it (2026-12-20; kept 2026-12-21, ADR 0019)

**Why.** A CoreScope dump (12-04..12-20): about 17 repeaters in one city moved from upstream firmware to
ZephCore 1.19.1 in two waves (12-10/12 and 12-16/17; dated by their per-hop delay and the FEAT2 advert tag). At every
observer there they are now the last to forward: mean 1.4-6.3 s from hearing the previous hop to hearing them, p90 6-13
s, against -1..+1 s for the upstream neighbours. Their copies are decoded about twice as often as before the switch
(per observer x1.3-1.9, per-node median x1.8-2.5) and the upstream neighbours' decode share did not fall against far
controls, so going last costs the others nothing; the cost is the tail. The cause in the code: every reception end
after a busy reading draws a fresh `getCADFailRetryDelay()` from the full window (§19-§21). In a burst of 15-20
copies a node that draws late in one gap starts again at the next, with no credit for the gaps it already waited
through, so a loser keeps losing until the burst ends. HU ZephCore nodes in sparser areas (repeater B)
are mid-pack, so it is density, not version.

**What it does.** 802.11 DCF's other half (§19 took the first: count from the end of the busy period): the count
freezes while the channel is busy and resumes with what was left.
- `Dispatcher::noteBusyAt(now)` at the first busy verdict (hold-rx, final gate, LBT refusal) keeps the time the count
  was stopped and the reception end it ran from (`getLastRxEndMillis()`, if under 2 s old). Later verdicts before the
  next reception end leave it alone: the timer fallback fires repeatedly inside one long reception (a hold-rx every
  60-200 ms), and the first flash build took the last of them as the stop, which inflated every remainder to the
  window cap (`retry=228` with `win` 19 on repeater A, 13:08 UTC); UNIT-DISPATCH-034 pins it. The stop is the hold's
  due time when a hold set after that reception end has run out, not the moment the loop noticed: with back-to-back
  packets the start estimate can fall before the count's start, and a late wake then grew a remainder by a slot
  (24 -> 36 ms, second build); UNIT-DISPATCH-035.
- At the next reception end (`checkSend()`'s `rx-end` branch), `frozenRetry()` takes the start of the reception that
  ended (`Radio::getLastRxStartMillis()`: end less `getEstAirtimeFor(len)`; `LoRaRadio` keeps end and length in one
  atomic word, `_rx_last`, so the RX callback does no float maths and a reader never pairs one packet's end with
  another's length). Remainder = stop time - max(reception start, count start), rounded up to whole slots, at least
  one, at most the window (`Mesh::getLbtWindowMs()` = slot x `lbtWindowSlots()`). The hold runs from the reception end
  as before.
- Fresh draw instead when the start is unknown (a CRC/header error: about 22% of receptions on repeater A, and the 45%
  of busy readings that are undecoded energy end on the timer fallback anyway), when the reception began after the
  stop (not the one that stopped the count), or with no count start.
- A transmit that gets out, or an empty queue, clears the frozen state. The forward's first wait is unchanged (one
  draw from the reception end, §21).

The remainder never grows: each new one is measured from a later reception start, so a node that keeps losing comes
back with fewer slots each time and goes first once it is down to one or two. Nodes that froze on the same reception
keep the spread of their original draws (their remainders are those draws less a common start), so ties are no more
likely than in the first gap; a fresh contender draws the whole window and lands behind them. What is unchanged: a
busy reading is never transmitted over; `cad.ceiling`, the starvation relax and the stuck-RX recovery.

**Trial switch (removed 2026-12-21).** The A/B builds had `set lbt.freeze off|on|ab` (RAM only; `ab` on when
`(uptime_ms / 1200000)` is even). After the A/B the switch, its CLI and its callbacks were removed; the freeze is always
on. The `rx-end` LBT line keeps `fz=`: `y` resumed a frozen remainder, `n` drew afresh, `-` nothing was frozen. Host
tests UNIT-DISPATCH-030..032, 034, 035 (033 tested the switch and went with it).

**A/B on repeater A (2026-12-20 13:16 to 12-21 13:10 UTC).** Image `frz-20261220c` (`build-bl-frz`), `lbt.freeze ab`, no
reboot, 72 blocks (36 on, 36 off), first 30 s of each left out; 1635 flood sends on, 1447 off. Pulled from diagsink, deduplicated.
- Flood `q` at `clr`: on p50 1511 / p90 3721 / max 21736 ms, off 1572 / 3660 / 10786. Under 30+ receptions per
  minute (70% of sends): on 1643 / 3909, off 1716 / 3891.
- Paired blocks (each on block against the off block after it, flood median): on lower in 25 of 36, sign test
  p = 0.03, median pair difference -111 ms; a block bootstrap of the pooled medians gives -61 ms, 95% CI -265..+137.
- So the median falls about 60-110 ms (4-7%) and the p90 does not move. The expectation above (tail falls, median
  barely) was wrong: with ~7 contenders per gap repeater A rarely loses many gaps in a row, and the gain shows as many
  slightly earlier sends. A denser site should see more.
- No cost seen: RX error share 23.1% in both arms; busy CAD followed by an errored reception 26.0% on, 25.1% off;
  busy share of LBT checks 72.5% / 71.4% (resumed remainders are short, so slightly more CADs per send: mean refusals
  before `clr` 3 vs 2). `final` re-queues 15 on / 10 off (Fisher p = 0.55). One `ceiling`, in an on block: a jam with
  51 receptions in 22 s while newer, higher-priority packets kept jumping the queue (`qa` 21.5 s over several
  packets); the pre-A/B image had a 26.6 s maximum streak over 45 h, so it is not the freeze.
- `fz=y` on 41% of rx-end wakes in on blocks; the rest drew afresh (undecoded energy, an RX error, or a reception that
  began after the stop).
- Decision 2026-12-21 (architect): keep, always on, no setting (ADR 0019).

**To check with the A/B data (2026-12-20; all closed 2026-12-21).** Ideas from 802.11's MAC, none implemented; decide each from the
repeater A LBT logs of this A/B before writing code.
1. *Ties under freezing.* Freezing keeps the order and spacing of the nodes it stops (every node subtracts the same
   reception start), so nodes do not converge; but two nodes that drew the same slot stay tied and collide once when
   they come out, where a fresh draw would usually have split them. Expected about two tied pairs per burst for 10
   nodes in a 22-slot window. Check: RX error share and `lbt.stats` `rx` (busy followed by a real reception) in on vs
   off blocks. If on is worse: add rand(0..2) slots to each resumed remainder. **Closed 2026-12-21:** no sign of
   ties in the A/B (RX errors 23.1% both arms, busy-then-error 26.0% on vs 25.1% off); no jitter added.
2. *No backoff after our own transmit (802.11 post-backoff).* From the code, `Dispatcher::loop()` sets no hold when
   a transmit completes, so a second packet already due gets its CAD at once while every neighbour is only starting
   its count from our end: we win back to back. Upstream does the same (`Dispatcher.cpp` 100-106, b65500ed: no hold
   unless the duty budget is low). **Confirmed on air 2026-12-20** (repeater A diagsink 11-20..25, 26138 own transmits): 88.9% are followed by a reception first, but 11.1% by our own next
   attempt with nothing heard between, a fixed 30-47 ms after our TX end (TX-done latency + CAD, no draw): `clr` 4.5%
   of all transmits (sent back to back, gap p50 32 ms), `busy` 6.6% (a neighbour with a 1-3 slot draw started first,
   p50 47 ms). Our CAD at about slot 2-3 of the neighbours' count is where their early draws land, so those 4.5% risk
   a clash as well as capturing the gap. Proposed: when a transmit completes with more queued, hold one draw from our
   own TX end (`holdTxUntil(end + getCADFailRetryDelay())`), so we contend like everyone else; cost about W/2 slots
   (~84 ms on repeater A) for a second queued packet. **Not pursued (decided 2026-12-20):** it adds delay where the goal
   is cutting ZephCore's per-hop delay (about +0.1-0.5 s for the 4.5% back-to-back sends, +5-20 ms averaged over all
   forwards), the benefit is fairness to neighbours plus collisions repeater A cannot see, and upstream behaves the same
   (no post-TX hold). Revisit only with evidence that our back-to-back sends cause collisions at other receivers
   (e.g. RX errors at a CoreScope observer near repeater A, timed against our `clr` lines).
3. *A smaller window for urgent packets (EDCA access categories).* The queue orders by priority, but a due packet of
   any type draws the same window. ACKs, path returns and direct forwards could draw a smaller one than floods (the
   12-07 live test lost about half the direct ACKs). Check: per-hop `q` and LBT waits of route=D and type 3/8 lines
   against floods. Measure separately from the freeze A/B.
4. *Size the window by idle slots (Idle Sense, Heusse et al. 2005; research, not the standard).* Tune the window so
   the mean idle slots between transmissions hits a target, measured locally from CAD clear/busy and the rx-end
   timeline, instead of the duplicate EMA. Largest change; only if the data says the window size is the problem.
   Check: idle gap lengths between `rxend` and the next start, against `get txdelay` win.
5. *A longer wait after a corrupted packet (EIFS).* A CRC error is often two copies of one flood colliding, so more
   copies are probably on the way; a larger draw after an error (or freezing as if decoded) may suit. Check: what
   follows `rxend err` within one airtime (another reception? our CAD busy?); `fz=n` share after errors.
6. *Know how long the channel will be busy (the duration field).* During a reception the fallback timer wakes the loop
   every 60-200 ms (`hold-rx`); the decoded header's length gives the end, so one wake would do. Power and wake-ups
   only, nothing on air. Check: `hold-rx` lines per reception.
**Offline results for 3-6 (2026-12-20,** repeater A diagsink 11-20..25, 851k LBT events, and 12-17 12:00..12-20 12:00,
305k events with zero reply delays (§34); the two sets agree):
- *3, smaller window for urgent packets: not needed for direct packets.* Direct TXT/REQ/RESP already go almost at once:
  LBT wait p50 23-24 ms, p90 0.35-0.8 s, 87-92% sent without a refusal (Dec). They rarely meet a flood burst. Flood
  ACKs and PATHs wait like every flood (LBT wait p50 1.3 s / 1.7 s; PATH sent without a refusal only 24%), and their
  queue priority 0 (§33) does not shorten LBT contention. A smaller window for flooded ACK/PATH is possible, but
  nothing shows that their delay is what loses ACKs (the 12-07 losses were direct ACKs, which wait 24 ms here). Not
  pursued.
- *4, Idle Sense: not pursued; revisit after the A/B only if the median, not the tail, is still the problem.* Inside
  bursts the idle gap between frames is p50 9.2 slots, mean 16.7 (Dec; Nov 9.1 / 16.1), against a rough saturated
  optimum of sqrt(Tc/2) = 3 slots (Tc = median airtime 213 ms = 17.8 slots). The gap is overstated: undecoded energy
  (45% of busy readings, LLD 03 §19) is not in the timeline. After a retry drawn from a reception end, another frame
  starts first 64%, CAD busy 23%, we send 14%: about a fair share with ~7 contenders, and the next start after an end
  is p50 86 ms (7 slots), about the mean of our 14-slot draw. Idle Sense converges only when every node runs it; in a
  mostly upstream mesh, shrinking our window mainly takes gaps from the neighbours.
- *5, a longer wait after an RX error: not pursued.* After an error the other half of the collision is often still
  on air (next decoded start p10 -31 ms, i.e. before the error's end), so the retry CAD reads busy 37-38% (22-23%
  after a decoded packet) and clear 5% (13-14%). LBT already catches it and a busy CAD costs one CAD; a longer wait
  would save CADs, not delay.
- *6, one wake per reception: not pursued.* During a deferral the fallback timer wakes the loop p50 3 times per
  reception (p90 5-6), about 0.4 extra wakes/s; CPU time is negligible beside RX current. Its only real cost is log
  volume in LBT builds (74k `hold-rx` lines in 3 days).

Not transferable: doubling the window after a collision (needs a missing ACK; floods have none, and 802.11 does not
double for broadcasts either), RTS/CTS (unicast reservation), fixed-timing standard ACKs (new frame on air, breaks
byte compatibility).

## 36. Window floor 16 slots: a same-slot tie costs the packet at a two-path node (2026-12-21, issue 137)

**Report.** GitHub issue 137 (xejarque, 2026-12-18, MeshBench 0.5.0, SF8/62.5): a diamond Alice -> Relay, Relay2 -> Bob,
Bob hearing only the relays. 1 of 9 floods both relays sent in the same 10 ms step, 116 ms after the reception, and
Bob decoded neither. Checked against the code: every forward waits `computeForwardDelay()`, one
`slot * (1 + rnd % W)` from the stamped reception end (§21); the slot is one CAD plus turnaround, so a node one slot
later sees the earlier preamble, and two in the same slot both read clear. Jitter inside the slot does not help (a
CAD only sees a transmit that started before it). With W = 10 (the floor, also before warmup) two forwarders tie
1 in 10; §21 counted a tie as one airtime, true for the channel, but at a node whose only paths are those two it is
the packet. Field match: 44-47% of repeater A/repeater B CRC errors were same-flood copies colliding 0-200 ms after the
previous copy (survey 2026-11-26).

**Upstream** (`examples/simple_repeater/MyMesh.cpp`, ff1d5a12): `getRetransmitDelay()` = `nextInt(0, 5*t + 1)`,
t = airtime x `tx_delay_factor` (0.5): continuous over 0-2.9 s at SF8/62.5, ties only within a preamble-detect time
(~2%), median wait about ten times ours. SNR ordering (issue option 2) was checked by the reporter: 11% vs 11.5% at
equal SNR, so not used.

**Change.** `LBT_BACKOFF_SLOTS` 10 -> 16 (architect, 2026-12-21). Two forwarders tie 6.3% (was 10%); with 4
contenders the lowest slot is unique 86% (was 81%). Cost: mean first draw 8.5 slots instead of 5.5, +36 ms at
SF7/62.5 kHz (12 ms slot), +60 ms at SF8/62.5, only where `2·est + 2 < 16` (est under 7: sparse sites, and every
node for its first four forwards); repeater A (est 5.9-6.5) had 13-15 slots, now 16. A frozen remainder (§35) is capped
by the same window. 20 slots (5%) was weighed and left: twice the delay for one more point. Not measured on air yet.

## 37. The duty-cycle exemption covers the node's own admin packets only (2026-12-24, audit 05 item 3.6)

**Before.** With the budget under half an MTU's airtime, any due REQ, RESPONSE, ANON_REQ or CONTROL in the queue opened the
gate, relayed ones included, and `getNextOutbound()` then sent whatever had the best priority. Flood requests and logins
are about a third of the airtime in the CoreScope data (ADR 0018), so a busy repeater went on relaying over its budget.
The reason given for the exemption (§13) is that the node itself stays reachable.

**Change** (the maintainer's decision). `Packet::_zc_own` is set in `sendPacket()` and cleared in `queueRetransmit()`, the one place
every relayed packet but an ACK goes through (a forwarder's other side included). `txBudgetAllowsSend()` returns the queue
index of the node's due admin packet with the best priority, and over budget `checkSend()` takes that one only
(`PacketManager::getOutboundPriority()` is new, for the re-queue after an LBT refusal). The rest wait for the refill, as
all packets do upstream (0ec90837: no exemption at all).

- **Cost.** Behind a repeater that has used its budget, requests and replies now wait like other traffic: from an empty budget
  about 4 s per packet at SF7/62.5 kHz and 10 %, and those that do not fit the queue are dropped.
- **Not exempt, before or now:** the reply to a flooded login or request (type PATH) and a CLI reply (TXT_MSG). They wait their
  turn by priority. Widening the list was not part of the decision.
- A relayed ACK is sent with `sendPacket()` and so counts as own; an ACK is not an admin type, so it is not exempt.
- UNIT-DISPATCH-037 (relayed: waits), 038 (own: alone, best first, keeps its place after a refusal); both fail on the old
  rule. 008 (own packet passes) is unchanged. Not run on hardware.

## 39. `sort_array` in 16 bits (2026-12-24, audit 05 item 6.2.4)

`BaseChatMesh::scanRecentContacts()` sorts indexes into the contact table. They were `int`, upstream's type; `uint16_t` saves 716 bytes
on a companion with 350 contacts. Fenced, as the file is shared.

## 40. Shared secrets: a cache of 8 in place of one per contact (2026-12-24, audit 05 item 6.2.6)

Upstream keeps the ECDH secret of every contact in `ContactInfo` once it has been calculated: 32 of a contact's 184 bytes, 11.4 KB at 358
slots. It was never saved, only recalculated after a reboot. `SharedSecretCache` keeps the 8 used last for the whole table (580 B).

- **Cost of a miss:** one X25519, 30.4 ms on an nRF52840 and 13.1 ms on an ESP32-S3 (`crypto_bench`, 2026-08-03), on the main thread. A
  sent text or request needs one. A received datagram for our one-byte hash needs one per contact with the sender's byte (1.4 on
  average at 350 contacts, `MAX_SEARCH_RESULTS` at most); `MacFailThrottle` bounds what junk can cost per source byte. The path return and ACK use
  the secret already found. Channel messages, adverts and forwarding need none.
- **Why 8:** it covers the contacts of a conversation and a polled repeater; 32 would cost 1.6 KB more, 0 would save 0.6 KB more and
  recalculate for every message.
- **Keyed by the peer's whole public key.** The cache remembers whose secrets it holds and empties itself when the node's identity changes
  (`CMD_IMPORT_PRIVATE_KEY`). That command reloaded all contacts from flash for this, as upstream does, and lost contact changes that
  were still waiting to be saved; the reload is gone. Entries do not move, so a returned pointer holds until 8 other peers have
  been asked for.
- `shared_secret_valid` is gone from the shared files (fenced). On PSRAM boards the contacts are in PSRAM and the cache is in DRAM: +0.6 KB there.
- **RAM:** Wio Tracker L1 238,624 -> 227,680 B, T1000-E 218,016 -> 207,136, LR2021 EVK (450 contacts) 220,504 -> 206,432. The contact limits
  of the boards without PSRAM are unchanged; a contact now takes 154 B, but the freed RAM stays free (decided 2026-12-24).
- UNIT-SECRET-001 to 003 (more contacts than entries, least recently used, new identity). On three boards 2026-12-24, audit 05 section 8.

## 41. One send wake, for the packet due first (2026-12-25, audit 05 finding 8.3)

Upstream polls `loop()`; here a delayed packet needs a wake. Each role has one `tx_drain_work`, and every `notifyTxQueued()` replaces its
delay. `sendPacket()` and `queueRetransmit()` asked for the packet just queued, and `checkSend()` returned without asking when nothing was
due yet, so a packet could sit in the queue without a wake until any other event (a reception, a TX end) or the maintenance deadline (15 s on
an idle repeater, the 5 s tick on a companion).
- **Fix:** `Dispatcher::notifyNextDue()` asks for the earliest schedule in the queue, from both queueing sites and from `checkSend()` when only
  later packets are queued. The waits under a hold, an LBT refusal or the duty budget are as before.
- **Reproduced** on the LR2021 EVK repeater: a remote `advert` (due after 1.5 s) followed by its CLI reply (due at once) went out after 10.2,
  13.5, 13.4, 13.4 and 13.4 s; with the fix after 2.2 s (airtime and the request included).
- UNIT-DISPATCH-039 (every order of delays) and -040 (a second forward during the first one's wait); both fail on the old code.
- **Effect on a busy repeater: small.** repeater A, 2026-12-24, 3437 sends: 53 were first looked at more than 100 ms late, 8 s in all, against
  5479 s of waiting, because receptions wake the loop all the time. It matters on quiet nodes and for delays over a second.

## 42. Where a forward's time goes on a dense node (2026-12-25)

repeater A's LBT log of 2026-12-24 (diagsink, 23.2 h, 3437 sends, 39,140 receptions; a bench script). Drawn delay 88 ms on average,
then 1594 ms until on air (p50 1296, p90 3662).

| receptions during the wait | share of floods | mean wait | refused CADs |
|---|---|---|---|
| 0 | 26% | 53 ms (p50 24) | 0.1 |
| 1 | 12% | 541 ms | 0.9 |
| 2 | 7% | 1052 ms | 1.8 |
| 3-4 | 17% | 1758 ms | 3.0 |
| 5-8 | 30% | 2528 ms | 3.6 |
| 9 and more | 8% | 4684 ms | 6.8 |

- Each reception costs about half a second: its airtime (median 244 ms), the slot draw after it, and further CADs. By what the packet waited after:
  a held reception 52%, the draw after a reception 23%, a refused CAD 16%, a header-less preamble 5%, our own transmit 1.4%.
- The software adds little: p50 1 ms from due to the first look, main loop and work queue included; 3 ms from a reception's end to the draw.
- False busy is not the cause (LLD 03 §24: under 0.5% of CADs). A `busy` line is stamped about 15 ms later than a `clr` line, so refusal rates
  by time since the last reception show a step at 48 ms that is not real.
- Waits over 10 s are bursts in which 2-6 of our own packets went first.
What is left is policy, not a fault: a node that never sends over traffic it hears goes after neighbours that do (§35).

**repeater A with the three fixes (2026-12-25, 07:56-10:00 UTC, 363 sends, 30.6 receptions/min).** Channel free: 18 ms from due to on air (24 before, LLD 03 §42). Overall 1546 ms mean, 1237 median,
within the days before (1894 on the 24th at 35.8 receptions/min, 1487 on the 23rd at 36.3). CAD at the operating level: 2 false of 154 probes.

## 43. Upstream port: 63 hops, one hash per ACK, short payloads (2026-12-27, upstream `786abf3c..a783b24a`)

- **A flood stops at 63 hashes** (`fb0aab44`, `a9a9885a`). With 1-byte hashes the byte limit alone (64) let a 64th hash in. The count
  field has 6 bits, so 64 spilled into the hash size: the packet went out as `path_len` 0x40, zero hops of 2 bytes, and any node whose
  seen table had dropped it flooded it again from the start. `flood.max` cannot catch it: its default is 64 and the count
  never passes 63. 2 and 3-byte hashes stop at 32 and 21. UNIT-CHAT-015.
- **A multipart ACK is hashed as the ACK it carries** (`17fb8b9e`, issue 4177). The packet hash includes the payload type, so the multipart and the plain copy of one
  ACK were two packets to the seen table. With `multi.acks 1` everywhere each relay forwarded both, 4 frames per hop
  in place of 2, and the endpoint handled the ACK twice. Upstream's simulation (6 relays, not hardware): 26 frames down to
  14; delivery at 10% loss per link 98.6% to 94.1%, at 30% 74.5% to 50.8%, because the accidental copies helped. `multi.acks` is 0 by
  default. UNIT-CHAT-016.
- **Fences gone, upstream has them now:** the TRACE header and whole-hash checks (`ba63c383`), the inner path of a PATH payload
  (`a557c2fd`), and `sendFlood()` returning a refused packet to the pool (`033dd4e6`). `traceVisitsOk()` stays ours.
- **CONTROL with no payload** (`ba63c383`): upstream text taken; ours never got there, as `Packet::readFrom()` refuses an empty payload.
- UNIT-CHAT-015 and -016 fail on the old `Mesh.cpp`. Not run on hardware.

## 44. `clear()` forgets every entry of a packet (2026-12-28, upstream `dc4de44a`)

`importContact()` clears the advert from the seen table before it loops the packet back. The table can hold the same hash twice:
`markSeen()` does not look for an existing entry, and an advert is marked when it is received and again when `shareContactZeroHop()` sends it.
`clear()` stopped at the first match, so the import was dropped as a duplicate while the app got an OK. It happens when a contact is shared,
deleted and imported again before 160 newer packets have pushed the entry out. A contact still in the list is not affected: its import is refused by
the advert timestamp anyway. `importContact()` is the only caller of `clear()`. UNIT-PACKET-009. Not run on hardware.
