# ADR 0016 — The native radios run on upstream's shared operation handling

Status: accepted (2026-11-30)

## Context

Since the move back to Zephyr `main` (ADR 0005) patch `0003` carried a complete operation state machine for the
SX126x: an atomic state word with compare-and-swap entry, its own DIO1 work handler, message queues for the
blocking calls, and the duty cycle, CAD and RX-busy gate on top. Upstream's parallel machinery was deleted by the
patch ("step A", 2026-09-19).

On 2026-11-23..26 upstream moved claiming, waiting, ending and interrupt dispatch out of `sx126x.c` into
`drivers/lora/native/common/lora_radio.c`, which every native driver is meant to share, with the radio supplying
`struct lora_radio_ops` (Carlo Caione, `8bee9cab8aa`..`d18a27f75b3`). `0003` then conflicted in 15 places, almost all
of them our state machine against code that no longer existed. ZephCore's LR11xx and LR20xx drivers
(`patches/zephyr-new/`) carry a third and fourth copy of the same machinery.

Three ways were weighed: keep our state machine and undo upstream's split for the SX126x only; patch our behaviour
into `lora_radio.c`; or extend `lora_radio.c` with small hooks and put the ZephCore operations in a file of our own.

## Decision

The SX126x runs on `lora_radio.c` (hybrid):

- `patches/zephyr/0021-lora-radio-hooks` owns `common/lora_radio.{c,h}` and adds only generic hooks: the interrupt
  work queue in the radio's config, the operation primitives exported, an op slot for CAD with an interrupt hook,
  duty-cycle periods in microseconds, RX re-armed before the async callback, failed receptions delivered on
  request, and an async reception that survives a timeout.
- The ZephCore operations live in `patches/zephyr-new/drivers/lora/native/sx126x/sx126x_zc.c`, copied whole into
  the tree: transmit and CAD taken from a running reception, LBT with the reception restored on busy, the
  calibration probe staying in Rx, in-place re-entry of a reception, the RX-busy gate and the parked-RX watchdog.
- `0003` keeps the chip code: the `lora_radio_ops`, configuration extras, errata, FEM, AGC and retention, CAD tables
  and the chip-level extension API.
- The adapter contract (`LoRaRadio` and `LoRaRadioOps`) does not change.
- The LR11xx and LR20xx move to `lora_radio.c` later, each as its own change. When the second radio moves, the parts
  of `sx126x_zc.c` that are not SX126x-specific become a shared file next to `lora_radio.c`; not before, so the
  shared interface is shaped by two users rather than guessed from one.

**Amendment 2026-11-30 (LR11xx).** The LR11xx moved the same day. The shared part is
`patches/zephyr-new/drivers/lora/native/common/lora_radio_zc.c`, built by `0021`; each radio gives it a
`struct lora_radio_zc_ops` (interrupt bits, IRQ peek/clear, CAD start/stop/arm, timing) and two policy flags:
`dc_no_poll` (the LR11xx forbids any bus access in a duty cycle, UM §7.2.6) and `busy_when_contended`. The driver data
starts with `struct lora_radio_data`, then `struct lora_radio_zc`. `sx126x_zc.c` keeps the SX126x ops, its parked-RX
watchdog and the extension wrappers. The LR11xx keeps its errata, the stuck-DIO1 and wedge recovery and the duty-cycle
stand-downs in `lr11xx_lora.c` (LLD 04 §21).

**Amendment 2026-11-30 (LR20xx).** The LR20xx moved too, so all three native radios share the layer. Its
chip-driven CAD_LBT (the chip transmits by itself on a clear CAD) is kept through one optional op,
`cad_tx_start`: the shared transmit asks for it under LBT and falls back to the host CAD and SetTx when the chip
cannot carry this transmit (`-ENOTSUP`); a clear verdict makes the operation the transmit. The LR20xx keeps PRAM,
PA tables, calibration, side detectors and its duty-cycle stand-downs in `lr20xx_lora.c` (LLD 05 §22).

**Amendment 2026-12-09 (Zephyr 66352b24010).** Upstream added three of `0021`'s hooks in its own form: the
interrupt work queue (`lora_radio_data.irq_workq`), the CAD op slot (`LORA_RADIO_OP_CAD` with `cad_start` and CAD
interrupt bits), and re-arming before the callback (`rx_rearm_before_callback`). The radios use the first and the
third; `0021` only extends the re-arm to duty cycles and failed receptions. Upstream's CAD handling ends the
operation and sleeps the radio on the verdict, but ours hands a clear channel to the transmit the chip already
started and restores the reception it interrupted. So our radios leave the CAD interrupt bits at 0 and `0021`
routes a CAD's interrupts to `irq_other`. Moving onto upstream's CAD needs a way to keep the radio awake after
the verdict, which is an upstream change.

**Amendment 2027-01-01 (ADR 0030).** The files named under `patches/zephyr-new/` above moved to ZephCore's Zephyr module:
`zephcore/drivers/lora/` holds `lora_radio_zc.{c,h}`, `sx126x_zc.{c,h}`, `lr11xx/` and `lr20xx/`. The module builds
them; `0021` and `0003` no longer touch a CMakeLists.

## Consequences

- Upstream's fixes to the operation handling reach us without porting. A bump that changes `lora_radio.c` conflicts
  only at the hook points; the ZephCore operations never conflict. `0003` shrank from +2369/-306 to about +1215/-81
  lines in `sx126x.c`; `lr11xx_lora.c` from 2,318 to 1,740 lines; `lr20xx_lora.c` from 3,541 to 2,700.
- A clean apply can still change behaviour the operations rely on (when RX restarts, what ending an operation does).
  The host tests UNIT-SX126X-ZC-* pin the sequences `sx126x_zc.c` implements; `lora_radio.c` itself is not in the
  repository, so its hooks are checked by reading the diff on every bump (`devdocs/WEST_UPDATE.md`).
- Interrupt work runs under the radio mutex throughout. The RX-busy gate keeps its lock-free paths.
- Deliberate behaviour changes are listed in LLD 03 §35 (`docs/lld/03-radio-contract.md`) ("Rebased onto the shared operation handling").
- Reverses the 2026-09-18 decision that our state machine wins over upstream's for the SX126x; the reasons for our
  operations (duty cycle, gate, LBT, probe) stand, only their home changed.
