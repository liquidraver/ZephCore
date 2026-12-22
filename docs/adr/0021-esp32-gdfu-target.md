# ADR 0021 — ESP32 nodes receive GDFU updates in the application

Status: proposed (2026-12-21)

## Context

On nRF52 with the [GDFU bootloader](https://github.com/jbrazio/gdfu-bootloader), `start ota` resets into a mode
that receives firmware over GFSK radio, so a node out of WiFi and BLE range can be updated from a proxy. ESP32
nodes have no such bootloader: MCUboot has no radio driver, and it is written once over USB.

## Decision

- `start gdfu` is a command of its own; `start ota` keeps its meaning on every platform (WiFi or BLE on ESP32).
- The GDFU v1 target runs in the application (`adapters/ota/gdfu_session.c`, `gdfu_target.c`). The command stores
  a request in memory that survives a reset and reboots; `main()` then runs the target instead of the mesh, so
  nothing else uses the radio, the RAM or the update slot. The image goes to MCUboot slot1, as with WiFi OTA.
- Compiled into server roles where the capability exists (`ZEPHCORE_GDFU`: an ESP32, for the inflater in its ROM, with an MCUboot update
  slot and the native SX126x driver).
- The band follows the node's LoRa frequency: below 600 MHz 433.175 MHz, below 900 MHz 864.1 MHz, else 915 MHz.
- The node's own TX power setting is the most a proxy can ask for: some boards have an amplifier behind the radio.
- A package names its board: the SoftDevice ID field holds `0xE000` plus 12 bits of the MD5 of `CONFIG_BOARD`.
  The target refuses any other package, and an nRF52 bootloader refuses these. Renaming a board changes its ID.
- The firmware in a package is a zlib stream (about 61 % of the image), inside a stored zip: the known senders
  refuse a deflated one, and pass the firmware on unread. The ROM's inflater unpacks it into the slot as it
  arrives. A plain MCUboot image is accepted too.
- The GDFU fast link is announced and used when the proxy offers it; otherwise one frame per acknowledgement.
  The beacon's board ID is 0, unknown.

## Consequences

- An aborted or interrupted transfer leaves the running firmware intact. The node returns to it after 10 minutes
  without a session; on nRF52 an interrupted transfer leaves it in the bootloader.
- START erases twice the size sent, which is the compressed one, and the end of the slot; an image that reaches
  further has the next 64 KB flash block erased on the way, and the proxy resends what was lost meanwhile. START
  erases in one call: the flash is far slower in sectors, which is what pieces off its block boundaries become.
  Erasing all of a 1.8 MB slot took 7.3 s on an ESP32-C6, so an 8 MB one would take about 32 s. The proxy waits 15 s
  for the answer and sends START up to five times, but ends the session 30 s after the first; the GDFU app gives up
  after 25 s.
- The inflater needs 44 KB of RAM. A node that does not have it leaves the mode without touching the slot.
- Images are not signed, as with the other OTA paths. While the mode is open, anyone in radio range who follows
  the protocol can install firmware; the command itself needs admin rights.
- The first firmware with this command still goes on over USB or WiFi.
- LR11xx boards have no GDFU target, and neither do companions: the XIAO C3 one would have less than 1 KB of
  RAM to spare next to the inflater. Most of them update over BLE (ADR 0011); the Heltec V3, Wireless Tracker and
  C6 ones only over USB.
