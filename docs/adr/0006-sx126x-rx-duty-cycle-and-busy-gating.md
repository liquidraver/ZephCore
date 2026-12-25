# ADR 0006 — SX126x: RX duty cycle from datasheet limits; four-layer RX-busy gating

Status: accepted (recorded 2026-09-25; code in `patches/zephyr/0003-lora-sx126x-native.patch`); amended 2026-11-19 (`cad.ceiling`), 2026-11-30 (duty-cycle BUSY)

## Context

**RX duty cycle (sniff mode)** — window timing is computed in `LoRaRadio::startReceive()` from primary-source
constraints (SX1261/2 DS §13.1.7 + AN1200.36): deaf time per cycle (sleep +
`hwWakeupTimeUs()` transition) ≤ `(P − 2D − 1)·Tsym` catch budget, and `2R + S ≥ (P + 14)·Tsym` so an early
preamble detect never times out mid-packet. `D = CONFIG_ZEPHCORE_LORA_DC_MIN_SYMBOLS` (8, per AN1200.36).
Drivers accept explicit periods only (no auto-compute). The SX126x patch additionally: pins RX gain (0x08AC) and
TX modulation (0x0889) into the warm-start retention list **once at chip init**, not per DC re-arm (DS §9.6 —
mandatory, else every wake after the first sleep loses 3 dB; the list lives in retention memory and survives
those wakes, so rewriting it per packet only added SPI to the DC deaf window).
`CONFIG_ZEPHCORE_LORA_RETENTION_DEBUG`, enabled by `boards/common/debug.conf`, reads the list and 0x08AC back at
install and after every DC packet, before `restart_rx` rewrites the gain, and warns if either was lost. The patch
also sets `StopTimerOnPreamble=1`, and runs a parked-RX watchdog (two-strike, sampling period
`2×(preamble+8)` symbols floored at 250 ms) that re-arms the cycle after a false preamble detect parks the chip
in RX. Presets whose preamble can't cover the budget (16 symbols at SF≥9, or TCXO transition too large) fall
back to continuous RX. `get dc.restarts` counts false-preamble re-arms.

**RX-busy gating (TX-during-RX prevention)** lives entirely in the SX126x patch and works in four layers:

1. **`rx_packet_active` latch** on `struct sx126x_data` — set by the work handler when `HEADER_VALID` fires on
   DIO1; cleared on `RX_DONE` / `CRC_ERR` / `RX_TX_TIMEOUT` / every RX (re)start / TX-state entry. The latch is
   the primary "we are receiving" signal across the entire payload phase. **Bounded by a payload deadline**
   (patch 0013, `header_seen_at_ms` + `sx126x_max_payload_ms()`): continuous RX has no symbol timer, so a
   `HEADER_VALID` whose packet never completes would otherwise pin the TX gate forever and silently mute the
   node. The bound is max-length-packet airtime at the current SF/BW +25% +100 ms, deliberately generous — it is
   a stuck-state safety net, not a timing mechanism.
2. **Preamble grace** in `sx126x_is_receiving()` — `PREAMBLE_DETECTED` is masked off DIO1 (would fire on noise)
   but visible in the IRQ register. When the poll observes it, a timestamp is recorded; the gate stays busy until
   either `HEADER_VALID` promotes the latch or an SF-aware grace `(preamble_len + 8) × 2^SF / BW` ms elapses.
   Foreign sync words release after the grace; real packets always promote the latch inside it. The poll path
   clears sticky reception bits only to *release* an expired preamble grace or a blown payload deadline (all
   three drivers); otherwise it is read-only.
3. **CAD-busy in-driver RX restore** — the SX126x `send_async` takes the radio from rest or from the running
   reception, and on a busy CAD hands it back to that reception before `-EBUSY` propagates to the C++ caller
   (`lora_radio_zc.c`: `zc_claim()` / `zc_release()`, since ADR 0016, shared with the LR11xx). LR20xx mirrors this in its own
   `send_async` LBT branch. `recv_async` on a running reception only takes the callback, so the C++ failure-path
   `startReceive()` is a no-op when the driver already restored RX.
4. **CAD-timeout recovery** — `mesh::Radio::recoverRxState()` (default no-op, overridden in `LoRaRadio` as
   `hwCancelReceive → _in_recv_mode=0 → _config_cached=false → startReceive`). `Dispatcher::checkSend()`'s CAD-timeout
   block (10 s, or 3 max-length packets, of RX-busy with no reception ending; 4 s from the first hold before
   2026-11-09) calls it and then tries the pending transmit, which still passes the final `isReceiving()` gate
   and the driver's LBT CAD: a CAD busy is never transmitted over (LLD 02 §13, §18), except past `cad.ceiling` (Amendment 2026-11-19).

The C++ adapter virtual is `hwIsReceiving()` (formerly `hwIsPreambleDetected` — renamed when the latch made the
old name a lie). It calls the family's `*_is_receiving()` through the ops table (`LoRaRadioOps.h`); that function
may clear bits only for those two releases — never a bit a pending DIO1 event still needs.

## Decision

As above; the other radio families mirror layers 3-4.

## Consequences

Any change to preamble length, DC timing or the IRQ handling must keep the two duty-cycle inequalities and the
four gating layers; bench-check with `get dc.restarts` and CAD stats.

## Amendment (2026-11-19): `cad.ceiling` sends a long-deferred packet without LBT

Layer 4's rule "a CAD busy is never transmitted over" now has one bounded exception. A packet whose first LBT
refusal (or final-gate deferral) is `cad.ceiling` seconds old (5-59, default 15) is sent without the driver's LBT
CAD (`Radio::startSendRawNoLbt()`). Reason: after about 20 s the other end's app has timed out, so a later send is
airtime spent for nothing. The receive gates still hold it: a reception in progress (`isReceiving()`, radio not
ready, previous TX ending) defers it as before, at most one packet. Roof diagsink, 80 h on three nodes: per-packet
holds of 15 s or more were 5.7 and 7.2 a day on the two hilltop repeaters and none on the third. Vanilla MeshCore
forces after 4 s of unbroken busy; ZephCore keeps LBT much longer because those long holds were mesh-wide bursts,
when a forced send lands in a busy channel. A forced send does not end the LBT refusal streak, so the 60 s
starvation relax still fires when the detector refuses everything. Detail: LLD 02 §27, LLD 03.

## Amendment (2026-11-30): the duty-cycle sleep phase answers the RX-busy query from BUSY

In RX duty cycle BUSY is high through the sleep phase, and layer 2's IRQ status read waited in
`sx126x_hal_wait_busy()` for the next RX window: ~18 ms on average, 25 ms worst, per `isReceiving()` (XIAO S3,
SF7/BW62.5). That released every transmit attempt at the start of an RX window, where the pre-TX CAD lands on the
packets the chip is about to catch. `sx126x_is_receiving()` now returns "not receiving" without an SPI access when
the reception is duty-cycled (`rx_duty_cycle_enabled` and state RX; `LORA_RADIO_OP_RX_DUTY_CYCLE` since ADR 0016)
and BUSY is high, under the driver lock (the test the parked-RX watchdog and
`get_rssi_inst` already use); `checkSend()` then defers on `isRadioReady()` (`hold-ready`, one slot draw). After a preamble the chip stays in RX with BUSY low (`StopTimerOnPreamble`), so
layers 1 and 2 are unchanged; outside duty cycle BUSY high still takes the read and the HAL's wake recovery. STM32WL
reads BUSY from `RFBUSYS`, as the watchdog does. Bench, 100 flood adverts 0.7 s apart into a duty-cycled repeater
(run order old, new, old): 85-86 received and 31-39% CAD busy, against ~66% and 67-71%. Pinned by UNIT-SX126X-GATE-001..003.
Rejected: routing `PREAMBLE_DETECTED` to DIO1 so the query never touches SPI; on the roof it held TX 25% more often
for no reception gain. Detail: LLD 03.

## Amendment (2026-12-25): a transmit due in the sleep phase wakes the chip

The slot draw of the amendment above (`hold-ready`) kept a due packet waiting although nothing was being received: a sleeping
duty cycle has found no preamble. `LoRaRadio::isRadioReady()` now counts BUSY as ready while the duty cycle is enabled; the driver
wakes the chip, confirms standby and runs the LBT CAD at once, as the LR11xx and LR20xx drivers do. The noise-floor sampler, which must
not wake the chip, reads BUSY itself. The RX-busy query is unchanged, so attempts are still not released at the start of an RX window.
Bench, RAK4631 with `rxduty` 1 forwarding under load: median wait after the drawn delay 940-1066 ms before, 353-623 ms after (three
runs), 549-551 ms with `rxduty` 0; receptions unchanged.
