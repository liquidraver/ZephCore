# ADR 0020 — A low-battery mode for repeaters, off by default

Status: accepted (2026-12-22)

## Context

A solar repeater (SenseCAP Solar P1) that ran its battery flat stayed dead after the sun had charged it again, until
5 V was connected to its USB port. The server roles took no action on a low battery: they ran until the supply
collapsed. A slow collapse can leave an nRF52840 locked up near 1.7 V, from where a rising supply does not restart it
(Meshtastic reproduced this on a RAK4631 with a bench supply, their PR 7882). That this is what happened on the P1 is
inferred from the code and those reports, not reproduced on the P1. The companion's answer, System OFF at 3.2 V, does not
suit an unattended node: nothing we arm wakes it when the battery recovers.

Upstream MeshCore has a boot lock below 3.3 V and disabled it (commit `3984b872`), because a fixed limit stopped nodes on
LiFePO4 and LTO cells. Meshtastic wakes the P1 by LPCOMP, a hardware comparator with a few fixed thresholds.

## Decision

- **D1.** Off by default, on every server role, with limits the operator can set. `set lowbatt on`,
  `set lowbatt.mv <eco> <sleep> <resume>`; defaults 3300, 3200 and 3600 mV.
- **D2. Eco**, below the first limit: GPS, LEDs, Radiacode reads and repeating off, as a RAM override that leaves the
  saved settings alone. The radio still receives, so remote admin works. It ends at the resume limit.
- **D3. Hibernate**, below the second: the node reboots and waits before the radio starts, with every load off, and
  reads the battery every 10 minutes. It starts at the resume limit or on external power. The same check runs at every
  boot, so a node that resets on a low battery does not start its radio.
- **D4.** `set eco on` enters eco by hand, with `lowbatt` on or off. It is saved, and ends at the resume limit too; set on
  a battery already above it, it ends after the battery has been below the limit and come back.
- **D5.** Three readings in a row, at least 30 s apart, make a change. The automatic mode does nothing on external power
  or without a battery reading (under 2000 mV).
- **D6.** No wake is added: the check runs in passes the event loop makes anyway, and not at all while both settings are
  off.

## Consequences

- A sleep the processor stays on for draws more than System OFF, but the limits are free to choose and it works on every
  platform. System OFF with LPCOMP was rejected: nRF52 only, and its threshold is a fixed fraction set by each board's
  divider.
- A long enough time without sun still drains the cell. Only a hardware cutoff prevents that.
- Only nRF52 boards sense external power. On the others an open USB console counts where the console is a USB CDC port;
  elsewhere a hibernating node starts once the battery is charged.
- A hibernating node does not answer over LoRa, and forgets nothing it had saved.
