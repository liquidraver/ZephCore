# ZephCore 1.19.3-zephcore

The app now works over USB on every ESP32 companion, and the LilyGo T-Beam updates like the other ESP32 boards.

> [!NOTE]
> A normal upgrade keeps your identity, settings, contacts and phone pairing. **LilyGo T-Beam:** see below, the first
> update needs the full image.

---

## LilyGo T-Beam: updates like every other ESP32 board

The T-Beam used a different flash layout from our other ESP32 boards, and a normal update from the MeshCore web flasher
could leave it unable to start ([flasher issue 26](https://github.com/meshcore-dev/flasher.meshcore.io/issues/26), reported by @googlarz).
It now has the same layout and the same files.

- **Coming from 1.19.2 or older, flash the `-merged.bin` (full install) once.** The `-update.bin` does not start on a node that
  never had the new layout. A full install without erasing keeps your identity and settings. A T-Beam that stopped starting is
  repaired the same way.
- Companions can be updated over Bluetooth (`start ota`), repeaters over WiFi (`start ota`) and over radio (`start gdfu`).

## The app over USB on every ESP32 companion

The app and the text console now work over the USB port on the Heltec V3, Heltec Wireless Tracker, LilyGo T-Beam, LilyGo
T-Lora C6, XIAO ESP32-C3 and XIAO ESP32-C6 too, beside Bluetooth and WiFi. To use the text console after the app was connected over
USB, restart the node.

This takes memory, so two boards hold fewer contacts: **Heltec V3 100 (was 110), Heltec Wireless Tracker 75 (was 100)**. If you
have more, favourites and the most recently changed ones are kept.

## Smaller fixes

- Joystick companions with a buzzer have Tools > Alarm: edit HH:MM digit by digit, choose repeat days and arm it.
  It rings with the display off or locked; any key dismisses it. The device must remain powered on.

- nRF52 and nRF54L boards no longer restart ("Restarted: SOFTWARE") when the Bluetooth connection to the phone gets stuck for a moment. The
  connection carries on.
- Opening the sensor or telemetry screen for your own companion no longer starts a GPS search. The app shows the last position, and the GPS keeps to
  its set period. A telemetry request from another node that may see your position still wakes it
  ([issue 142](https://github.com/liquidraver/ZephCore/issues/142), reported by @marcelverdult).
