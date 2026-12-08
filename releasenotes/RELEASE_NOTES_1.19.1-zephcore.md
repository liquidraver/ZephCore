# ZephCore 1.19.1-zephcore

---

## Other changes

- **TTGO LoRa32 (SX1276, source-only):** the radio now runs on Zephyr's LoRa Basics Modem backend instead of
  loramac-node, which takes MeshCore's 62.5 kHz bandwidth without a ZephCore patch. RSSI is still reported as
  packet RSSI, and a received frame whose header says it carries no CRC is still dropped. Not yet tested on air.
