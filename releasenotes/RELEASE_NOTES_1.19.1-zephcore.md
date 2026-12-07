# ZephCore 1.19.1-zephcore

---

## ESP32-S31 bring-up (source-only)

The Espressif ESP32-S31-Function-CoreBoard-1 with an SX1262 module on its J2 header builds as a
repeater (`esp32s31_function_coreboard/esp32s31/hpcore`, `--sysbuild`). The SoC has no BLE controller
or Wi-Fi driver in Zephyr yet, so there is no companion build and no Wi-Fi OTA; the CLI is on UART0.
No firmware is published for it.
