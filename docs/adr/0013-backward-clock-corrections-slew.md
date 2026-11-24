# ADR 0013 — A backward clock correction is slewed, never stepped

Status: accepted (2026-11-24)

## Context

- Every time set but GPS and `clkreboot` was forward-only: the app's set-time (`CMD_SET_DEVICE_TIME`), `time`,
  `clock sync`, and meshtimesync on companions and room servers. Upstream MeshCore has the same rule for the app
  and CLI. A clock that is ahead could never be pulled back: only `clkreboot`, a reboot and a new set.
- Bench, 2026-11-23/24, against a PC disciplined to a LAN stratum-1 server: every node ran fast. Wio Tracker L1
  +15 to +19 ppm (32 kHz crystal, temperature dependent), XIAO ESP32-S3 +24 ppm awake, +167 ppm in light sleep
  with a BLE link and +492 ppm with none (the RC slow clock counts sleep). A sleeping ESP32 gains
  about 42 s a day; users saw the app's clock hint come back after every sync.
- A backward step is not an option: replay checks hold the highest timestamp seen from each sender (adverts,
  logins, requests), so a node whose clock steps back by Δ is refused for Δ.
- A learned drift correction (a drift file) was rejected: the crystal rate moves with temperature
  (-0.034 ppm/°C², -27 ppm at -3 °C) and the light-sleep rate with how the node sleeps.
- Widening the GPS guard and meshtimesync ppm limits by a hand-picked bound was rejected (architect: no
  hand-made numbers).

## Decision

- `ZephyrRTCClock::setCurrentTime()` steps to a time at or after the current second, and slews to an earlier
  one: the clock runs at 11/12 of real time until the lead is gone, then at full speed. The time shown never
  decreases. 1/12 is chrony's default `maxslewrate` (83,333 ppm): a 30 s lead is gone in 6 minutes, an hour in
  12 hours. The arithmetic is `helpers/ClockSlew.h`, host-tested.
- A new set during a slew starts from the time shown at that moment: an earlier one restarts the slew towards
  it, a later one steps and ends it. A wrong target is therefore undone by the next good set.
- The rule is inside the clock, so every source gets it: the app, `time`, `clock sync`, GPS, SNTP and
  meshtimesync. The app, `time` and `clock sync` accept an earlier time unless it is before the firmware's
  build day (`FIRMWARE_BUILD_EPOCH`), which is refused as before.
- `clkreboot` keeps stepping back: it calls `RTCClock::resetCurrentTime()` (a `// ZEPHCORE:` addition to the
  upstream interface; its default is `setCurrentTime()`).
- The hardware RTC chip is written on a step, and after a slew once it has finished, never with a time still
  ahead. The reset-surviving backup in no-init RAM holds the time shown, so a reboot during a slew restarts
  from that time and the lead it had left is dropped.
- The repeater no longer shifts its neighbour and client times or resets its rate limiters after a backward
  meshtimesync correction: the clock does not jump, so nothing underflows or wedges.
- No cap on the size of a backward correction. meshtimesync keeps its own limits (±1 h, one per 6 h, 7-day
  suppression after a manual or GPS set); companions and room servers still skip its backward verdicts.

## Consequences

- A fast clock is corrected by any time source without locking anyone out; the "wall clock only moves forward"
  invariant now holds for every path but `clkreboot`.
- While a slew runs, timestamps advance 8 % slower and `getCurrentTime()` lags the target by the remaining lead.
  The app may keep showing its clock hint until the slew is done (accepted by the architect).
- A wrong backward set (a phone in the wrong time zone) slows the clock until the next correct set instead of
  being refused.
- Open: meshtimesync's backward skip on companions and room servers could now be lifted; the GPS guard compares
  GPS time with the time shown, not the slew target.
