# ADR 0019 — A busy channel pauses a repeater's backoff, it does not restart it

Status: accepted (2026-12-21)

## Context

A CoreScope packet database (2026-12-04 to 12-20) shows the Bratislava repeaters that moved to ZephCore 1.19.1
forwarding last at every SK observer: mean 1.4-6.3 s after the previous hop, p90 6-13 s, against -1..+1 s for their
upstream neighbours. Their copies are decoded more often than before the switch and the neighbours lost nothing, so
the cost is delay alone. The cause: after every busy reading the retry is a fresh draw from the whole window, measured
from the end of the reception. In a burst of 15-20 copies a node that draws late in one gap starts over in the next,
so it keeps losing until the burst ends.

Upstream MeshCore (ff1d5a12, 2026-12-19) retries a busy channel after a fresh `nextInt(1, 4) * 120` ms
(`Mesh::getCADFailRetryDelay()`, `Dispatcher::checkSend()`), counted from the moment it gave up, not from a reception
end; it keeps no credit either. 802.11 DCF freezes the backoff counter while the medium is busy and resumes it
afterwards.

## Decision

- **D1.** At the first busy verdict (RX hold, final gate, LBT refusal) the dispatcher keeps when the count stopped and
  which reception end it ran from. At the next reception end the retry is what was left of the count when that
  reception began: in whole slots, at least one, at most the window.
- **D2.** A fresh draw when the reception's start is unknown (RX error), when it began after the count stopped, or
  when the count's start is unknown. A transmit that gets out, or an empty queue, clears the frozen state. The first
  wait of a forward is unchanged.
- **D3.** Always on, no setting and no pref. The trial switch used for the A/B is removed.
- **D4.** Nothing changes on the air or in the companion protocol: only when a node transmits.

## Consequences

- A/B on one repeater, 24 h, 36 twenty-minute blocks of each: the flood median at the LBT clear falls 60-110 ms (25 of
  36 block pairs, sign test p = 0.03); the p90 is unchanged. RX errors (23.1% both), busy-then-error, re-queues and
  ceiling hits show no cost. With ~7 contenders per gap that site gains little; denser sites should gain more.
- Two nodes that drew the same slot stay tied after a freeze; the A/B showed no rise in collisions from it, so no
  jitter was added.
- Slightly more CADs per send (short resumed remainders): about one more LBT refusal before a send on average.
- `Radio` gains `getLastRxStartMillis()` (end less estimated airtime; `LoRaRadio` packs end and length in one atomic).
- The other 802.11 ideas looked at (post-backoff, EDCA, Idle Sense, EIFS, the duration field) were not pursued.
