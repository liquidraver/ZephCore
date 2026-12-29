# ADR 0009 — WiFi companion: which boards, at what contact count

Status: accepted (recorded 2026-09-25)

## Context

**WiFi companion** (`CONFIG_ZEPHCORE_COMPANION_WIFI`, `boards/common/wifi_companion.conf`): auto-added to
companion builds of boards whose `zephcore.yml` declares `capabilities: wifi: true`. On the PSRAM ESP32-S3
boards the WiFi heap, network buffers and the `CompanionMesh` object go to PSRAM. Four no-PSRAM boards also
declare it (Heltec V3 and Wireless Tracker at 140/130 contacts, 120/110 since 2026-10-09 when their companions gained light sleep, both C6 boards at 280, at the default of 250 since 2026-12-25; the offline queue stays
256): each sets `ZEPHCORE_MAX_CONTACTS` in `board.conf` to the largest count that links, and an S3 without PSRAM
also gets bounded WiFi buffers and a measured 72 KB heap (Kconfig, `HEAP_MEM_POOL_IGNORE_MIN`). Tracker V2, C3
and the classic ESP32 boards do not fit WiFi + BLE (DRAM). Upstream's
`set/get wifi.ssid|pwd|enabled`, `set wifi.clear`, `get wifi.status|ip`; applied on reboot; TCP port
`CONFIG_ZEPHCORE_TCP_PORT` (5000, as upstream). The Zephyr ESP32 WiFi stack needed patches `0017`/`0018` and
hal_espressif `0001` to survive traffic bursts; since the 2026-09-26 Zephyr bump only `0017` remained (the other
two fixes are upstream, `67151dfaf73` and hal_espressif `af97fb02df`), and since the 2026-11-23 bump none: upstream
`30ccc940f63` drops the frame instead of waiting, as `0017` did (§13).

## Decision

WiFi + BLE on every board that can hold both; fewer contacts on the no-PSRAM ones rather than dropping WiFi.

## Consequences

Since the 2026-11-23 Zephyr bump the ESP32 Wi-Fi RX path no longer blocks upstream (`30ccc940f63`, `0017` retired).
A Zephyr change that brings the wait back needs the flood test again (LLD 08 §13).

The four no-PSRAM WiFi boards also go without BLE OTA (`ble_ota: false`, 2026-10-26): it needs about 6 KB
more DRAM than they have at these contact counts, and the contacts were kept ([ADR 0011](0011-esp32-companion-ble-ota.md)).

**Wired companion beside it (2026-12-29).** Every ESP32 companion also serves the app over its USB port: native USB on
the S3 boards of [ADR 0002](0002-esp32s3-native-usb-companion.md), else the UART the board names as
`zephcore,companion-uart` (a USB-UART bridge, or the USB Serial/JTAG peripheral). It costs about 5 KB of DRAM, paid in
contacts on the two boards that had none to spare: Heltec V3 110 to 100, Wireless Tracker 100 to 75. Measured again that
day with WiFi and BLE at 100 contacts: Tracker V2 22 KB over, XIAO C3 41 KB over, T-Beam 53 KB over. None of them gets WiFi:
even without contacts it would not fit, or barely.
