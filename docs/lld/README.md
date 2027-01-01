# Low-level design notes

Per-area design notes: why the code is the way it is, the measurements behind its numbers, and the history of each
change. They complement `docs/DESIGN.md` (system view), `docs/ARCHITECTURE.md` (component reference) and
`docs/adr/` (decisions).

These are published copies of the maintainer's working notes, refreshed at release time with local bench details
removed. Live-mesh nodes are named "repeater A" to "D". The maintainer keeps the source, so these files are
not edited in a PR; report a correction as an issue.

| File | Area |
|---|---|
| `01-build-config.md` | build, config chain, patches, CI |
| `02-core-mesh.md` | core mesh, routing, contention |
| `03-radio-contract.md` | radio adapter, noise floor, CAD, LBT |
| `04-lr11xx.md` | LR11xx driver, LR1110 updater |
| `05-lr20xx-sx127x.md` | LR20xx, SX127x, their boards |
| `07b-event-loops.md` | event loops, composition roots |
| `08-connectivity.md` | BLE, USB, TCP, WiFi, MQTT, OTA |
| `09-storage-prefs.md` | datastores, prefs, flash layout |
| `10-peripherals-power.md` | GPS, clock, RNG, board, sensors, LEDs |
| `11-ui.md` | display, input, UI variants |
| `13-power-management.md` | power management, sleep |

References to LLD 06, 07, 12 and 14 point to notes that are not published. "Audit 05" is not published
either. Some sections are kept short or left out on purpose.
