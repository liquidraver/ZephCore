# ZephCore 1.19.1-zephcore

A repeater or room server can now read a Radiacode radiation meter over Bluetooth and report it in telemetry.

> [!NOTE]
> A normal upgrade keeps your identity, settings, contacts and phone pairing.

---

## Contact changes are kept with a full contact list

On a companion without external flash (T1000-E and other nRF52840 boards without QSPI), a contact list above about
320 contacts could no longer be saved: a rename, a new path or a deleted contact looked fine in the app but was gone
after the next restart. Contacts are now stored in small pieces and only the pieces that changed are written, so a
full list saves like a short one, and the flash wears less. This applies to every companion.

- The first start after the upgrade converts the existing contact list; nothing to do.
- Going back to an older firmware after this one starts with an empty contact list.

Thanks to [@xejarque](https://github.com/xejarque) for reporting it, with the cause and a reproduction:
[#131](https://github.com/liquidraver/ZephCore/issues/131).

---

## Radiacode dose-rate meter on a repeater or room server

A repeater or room server with a [Radiacode](https://radiacode.com) meter nearby reads it over Bluetooth and
reports the dose rate in telemetry, so it can serve as a background-radiation station on the mesh.

- **Off until you turn it on:** `set rad on`. Off, the node does no Bluetooth at all.
- **A read** finds the first Radiacode it hears, connects, reads, and disconnects again, in 2 to 5 seconds. Between
  reads the meter is free for its phone app. The node remembers the meter's address and looks for it again only if
  it stops answering.
- **When it reads:** at once when turned on, then every `set rad duty` seconds (default 1 hour; `30m`, `2h` and so on
  work; `0` reads only when asked). A telemetry request and `get rad` also start a fresh read, at most one every
  30 seconds, so asking again a few seconds later gets a new value.
- **`get rad`** shows the last read: `> 0.09 µSv/h, 885 cpm, 26.4C, bat 99%, 226.7 µSv, rssi -61, 12s ago`, that
  is the dose rate, counts per minute, the meter's temperature, its battery, the dose it has accumulated, the
  Bluetooth signal and the age of the read. A failed read adds `err:` and the reason, and the last good values
  stay. `get rad duty` shows the period.
- **Telemetry** (logins other than guest, as for every environment sensor) carries the last read on its own
  channel after the node's other sensors. The MeshCore app names each value after its type, so they show as:
  *analog input* = dose rate in µSv/h, *generic sensor* = counts per minute, *temperature* = the meter's
  temperature, *percentage* = the meter's battery, and a second *generic sensor* = accumulated dose in whole µSv.
- **Battery and accumulated dose** appear once the meter has sent them, which it does every few minutes, so they can
  be missing from the first reads.
- **Wi-Fi nearby can make reads fail** with `err: disconnected 0x3e`: a 2.4 GHz Wi-Fi device close to the meter,
  especially on Wi-Fi channels 4 to 6, drowns out one of the three channels Bluetooth connects on. Wi-Fi channel 11,
  or more distance between the meter and the Wi-Fi device, helps. A failed read is simply tried again at the next
  period or request.
- **Not in the published firmware.** Build it yourself by adding `boards/common/radiacode.conf` after the role, for
  example `-DEXTRA_CONF_FILE="boards/common/repeater.conf;boards/common/radiacode.conf"`. It turns Bluetooth on in
  the server build and takes about 94 KB of flash and 21 KB of RAM on an nRF52840.
- Made for the RC-110 with firmware 4.15; other Radiacode models and firmware may answer differently.

## Ten fewer contacts on four Wi-Fi companions

The Wi-Fi companion firmware for four boards without PSRAM holds 10 fewer contacts, to make room for a Zephyr update:

| Board | Contacts |
|---|---|
| Heltec WiFi LoRa 32 V3 | 120 → 110 |
| Heltec Wireless Tracker | 110 → 100 |
| Seeed XIAO ESP32-C6 | 280 → 270 |
| LilyGo T-Lora C6 | 280 → 270 |

If one of these has more contacts than its new limit, the extra ones are not kept after the upgrade: without
overwrite-when-full the last ones in the list are not loaded, with it the oldest non-favourites give way. They are
gone once the contact list is next saved. Remove contacts you no longer need before upgrading.
