# ZephCore 1.19.1-zephcore

Full contact lists save again on companions without external flash, repeaters and room servers can report a
Radiacode radiation meter in telemetry, and there is a new sensor role to build yourself.

> [!NOTE]
> A normal upgrade keeps your identity, settings, contacts and phone pairing. Going back to an older firmware
> afterwards starts with an empty contact list.

---

## Contact changes are kept with a full contact list

On companions without external flash (T1000-E and other nRF52840 boards without QSPI), changes to a list above
about 320 contacts (a rename, a new path, a deletion) were lost at the next restart. Contacts are now stored in
small pieces and only changed pieces are written, so a full list saves like a short one and the flash wears less.
This applies to every companion; the first start converts the existing list.

Thanks to [@xejarque](https://github.com/xejarque) for the report, cause and reproduction:
[#131](https://github.com/liquidraver/ZephCore/issues/131).

## Radiacode dose-rate meter on a repeater or room server

A repeater or room server reads a nearby [Radiacode](https://radiacode.com) meter over Bluetooth and reports the dose
rate in telemetry, as a background-radiation station on the mesh.

- **`set rad on`** turns it on (off by default; off, the node does no Bluetooth). Each read connects, reads and
  disconnects in 2 to 5 seconds, so the meter stays free for its phone app.
- **`set rad duty`** sets the period (default 1 hour; `30m`, `2h` work; `0` reads only when asked). A telemetry
  request or `get rad` also starts a fresh read, at most one every 30 seconds.
- **`get rad`** shows the last read, e.g. `> 0.09 µSv/h, 885 cpm, 26.4C, bat 99%, 226.7 µSv, rssi -61, 12s ago`; a
  failed read adds `err:` and keeps the last good values.
- **Telemetry** (non-guest logins) shows in the MeshCore app as *analog input* = µSv/h, *generic sensor* = cpm,
  *temperature*, *percentage* = meter battery, and a second *generic sensor* = accumulated dose in µSv. Battery and
  dose appear a few minutes after the first read.
- **`err: disconnected 0x3e`** usually means a 2.4 GHz Wi-Fi device close to the meter (worst on Wi-Fi channels 4
  to 6); more distance or Wi-Fi channel 11 helps.
- **Not in the published firmware:** build with `boards/common/radiacode.conf` after the role, e.g.
  `-DEXTRA_CONF_FILE="boards/common/repeater.conf;boards/common/radiacode.conf"` (about 94 KB flash and 21 KB RAM on
  an nRF52840). Made for the RC-110 with firmware 4.15.

## Sensor role (build it yourself)

MeshCore's sensor node, as a new role: a headless node that reports its battery, its sensors and a nearby Radiacode
meter, keeps a history for minimum / maximum / average queries, pushes readings to clients that subscribe, and sends
alert messages to its admins. Build with `-DEXTRA_CONF_FILE="boards/common/sensor.conf"`; not in the published
firmware yet.

- **Never a repeater:** a sensor does not forward other nodes' packets, and `set repeat on` is refused.
- **Alerts you set:** `alert add 1 volt below 3.6 3.7 lo Battery is low` and the like, on any telemetry value
  (battery, temperature, humidity, the Radiacode's dose rate, ...), each with a level at which it clears again, so a
  value sitting at the threshold does not alert again on every reading. It starts with MeshCore's two battery alerts.
- **History you choose:** `series add` picks which values are kept and how often; it starts with the battery every
  5 minutes for a day. Minimum / maximum / average answers now count only real readings.
- **`sensor.interval`** sets how often it reads (default every minute); `io` reads and writes a board's user pins
  where the board defines them.
- **Radiacode:** every sensor on a board with Bluetooth can read a Radiacode meter (`set rad on`).
- It floods only where MeshCore's sensor does: no periodic flood advert by default.

## Repeaters stop relaying requests that never get an answer

Automated tools that poll or log in to a node that never answers keep flooding the whole mesh with the same
requests, every few seconds to every few minutes, for days. A repeater now notices when a requester's requests to a
target go unanswered (8 requests over at least 2 hours) and then relays only one of them per hour. The first reply
from the target switches the pair back to normal. Messages, channel messages, path returns and adverts are never
held back, and requests to the repeater itself always get through.

- **On by default.** `filter off` stops holding requests back; the repeater keeps learning, so `filter on` acts at
  once.
- **`filter dead`** lists the pairs being held back and **`filter top`** the busiest requesters, so an operator can
  find the tools behind them. `filter` shows the counts, `filter clear` starts over.
- What the repeater has learned survives a restart; a pair not heard for 7 days is forgotten.
- Replaces the earlier unannounced repeater filter.

## Adverts mark ZephCore nodes

Adverts from companions, repeaters and room servers now carry a small ZephCore marker with the firmware version in
the advert's reserved extra field, so mesh maps can tell ZephCore nodes and versions apart. Other MeshCore firmware
and apps ignore the field; each advert is 2 bytes longer. This is temporary.

## Ten fewer contacts on four Wi-Fi companions

To make room for the Zephyr update, the Wi-Fi companion firmware on four boards without PSRAM holds 10 fewer
contacts:

| Board | Contacts |
|---|---|
| Heltec WiFi LoRa 32 V3 | 120 → 110 |
| Heltec Wireless Tracker | 110 → 100 |
| Seeed XIAO ESP32-C6 | 280 → 270 |
| LilyGo T-Lora C6 | 280 → 270 |

Contacts above the new limit are dropped at the next save (the last in the list, or with overwrite-when-full the
oldest non-favourites). Remove contacts you no longer need before upgrading.

## Other changes

- **Companions:** an advert that claims no node type is ignored. Repeats of such an advert each took a new contact
  slot until the list was full (as upstream MeshCore).
- **Repeaters:** the guard against re-flooding damaged copies (`twin.guard`) now needs about 510 bytes of RAM instead
  of 3 KB. It only looks at the last 20 bytes of a packet, where nearly all of the damage is.
- **New board, build it yourself:** Espressif ESP32-S31-Function-CoreBoard-1 with an SX1262 module, repeater only
  (thanks to [@marekmatej](https://github.com/marekmatej)).
- **TTGO LoRa32 (build it yourself):** moved to Zephyr's LoRa Basics Modem radio driver, and a packet whose header
  arrives without its CRC flag is now dropped instead of being passed on unchecked.
- **Zephyr updated** to a December 2026 `main`. A transmit is now given twice its airtime plus 100 ms to complete,
  Zephyr's own rule. Thanks to [@marekmatej](https://github.com/marekmatej), who did most of the work.
