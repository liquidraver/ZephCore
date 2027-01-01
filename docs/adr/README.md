# Architecture decision records

One decision per file: Context / Decision / Consequences / Status. Recorded 2026-09-25 at the end of the
restructure; most describe decisions taken earlier. The system view is in [../DESIGN.md](../DESIGN.md).

| # | Decision |
|---|---|
| [0001](0001-esp32-boot-and-flash-layout.md) | ESP32 boot: simple boot for plain builds, MCUboot for OTA builds and releases |
| [0002](0002-esp32s3-native-usb-companion.md) | ESP32-S3 companions use native USB; `start dfu` restores USB-Serial-JTAG |
| [0003](0003-devicetree-overlay-precedence.md) | Devicetree overlays: board.overlay first, conf-paired after it |
| [0004](0004-ble-privacy.md) | BLE privacy off on nRF/MG24, on for ESP32-S3 (identity advertising) |
| [0005](0005-zephyr-main-pin.md) | Track Zephyr `main`, pinned; the migration changes not to undo |
| [0006](0006-sx126x-rx-duty-cycle-and-busy-gating.md) | SX126x RX duty cycle and four-layer RX-busy gating |
| [0007](0007-adaptive-contention-window.md) | Adaptive contention window instead of static tx/rx delays |
| [0008](0008-storage-and-settings-backend.md) | Storage layout, power-loss writes, BLE bonds in NVS |
| [0009](0009-wifi-companion-boards.md) | WiFi companion boards and contact counts |
| [0011](0011-esp32-companion-ble-ota.md) | ESP32 companions update over BLE with MCUmgr (sysbuild builds; `ble_ota: false` opts a board out) |
| [0013](0013-backward-clock-corrections-slew.md) | A backward clock correction is slewed at 1/12, never stepped; only `clkreboot` steps back |
| [0014](0014-repeater-twin-guard.md) | A repeater does not re-flood a damaged copy (1-24 bits off) of a flood it forwarded; `twin.guard`, default on |
| [0015](0015-forwarder-role.md) | Forwarder role: two radios, one node, forward only (never repeat); `prefs_b.json` and `fwd` rules |
| [0016](0016-sx126x-on-shared-lora-radio.md) | The native radios (SX126x, LR11xx, LR20xx) run on upstream's `lora_radio.c`: generic hooks in patch 0021, ZephCore operations in `lora_radio_zc.c` |
| [0017](0017-sensor-role.md) | Sensor role: upstream's simple_sensor in upstream shape, an endpoint (never forwards); configurable alerts and series; floods only where upstream does |
| [0018](0018-dead-pair-filter.md) | Repeaters back off from flood request pairs that never get an answer: one per hour after 8 unanswered over 2 h (7 days once answered), and from requesters unanswered by 8+ targets (sweepers); `filter`, default on |
| [0019](0019-frozen-lbt-backoff.md) | A busy channel pauses a repeater's backoff instead of restarting it: the retry after a reception is what was left of the count (802.11 DCF freeze); always on |
| [0020](0020-server-low-battery-mode.md) | Repeaters and other servers get a low-battery mode, off by default: eco (GPS, LEDs, repeating off), then hibernate with the radio off until the battery recovers; `set eco on` by hand |
| [0021](0021-esp32-gdfu-target.md) | ESP32 nodes receive GDFU radio updates in the application (`start gdfu`), into MCUboot slot1 |
| [0030](0030-own-drivers-as-zephyr-module.md) | Our own drivers, bindings and driver headers are a Zephyr module in this repo; only changes to Zephyr's files are patches |
