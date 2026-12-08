# ZephCore 1.19.1-zephcore

---

## Other changes

- **Zephyr updated** to main of 2026-12-08 (8b1b6814f24). The LoRa radios now take upstream's transmit timeout
  (twice the airtime plus 100 ms; it was airtime + 25% + 500 ms with a 5-10 s floor), which only matters when a
  transmission never completes. No other change is expected on air.
- **Fewer contacts on four ESP32 WiFi companions without PSRAM:** the new Zephyr's ESP32 SPI driver needs about
  1.3 KB more internal RAM, which these boards did not have. Heltec WiFi LoRa 32 V3 goes from 120 to 110 contacts,
  Heltec Wireless Tracker from 110 to 100, XIAO ESP32-C6 and LilyGo T-LoRa C6 from 280 to 270. A contacts file
  holding more is truncated to the new limit on first boot.
