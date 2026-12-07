# ZephCore 1.19.0-zephcore

Companions keep routes that work and get acknowledgements through more often, two apps can be connected at once
without holding each other up, and nRF52 nodes can be updated over the air with the GDFU bootloader.

> [!NOTE]
> A normal upgrade keeps your identity, settings, contacts and phone pairing.

---

## Direct messages: steadier routes, fewer lost acknowledgements

A companion learns its route to a contact from the first flood copy that reached it, and until now every new
route replaced the last one, even a route that was working. On a busy mesh the first copy often took weak hops
that a flood survives and a direct message does not, so a contact's route could change several times an hour, and
messages that had been getting through started to fail.

- **A route that delivered is kept.** Once a direct message to a contact is acknowledged, the companion keeps that
  route when a later reply brings a different one. It lets the route go after two direct messages in a row get no
  acknowledgement, when the app resets the path, or when the contact shows it missed our acknowledgement. This
  covers the eight contacts most recently messaged this way, and starts over after a restart.
- **A lost acknowledgement is sent again by flood.** When the app on the other side sends the same message again
  because it never saw our acknowledgement, the companion now floods the acknowledgement for that repeat instead
  of sending it back over the route that lost it, once per message. A MeshCore node that receives it answers with
  its route, so the companion learns a fresh route back at the same time.
- **Repeaters send acknowledgements and route replies first.** After the channel has been busy for a while, a
  repeater has a queue of packets to send; a flooded acknowledgement or route reply now goes before channel
  messages and adverts waiting with it, so it is less likely to arrive after the sender has given up.
- **The app waits a little longer for the answer to a flooded message** (24 instead of 16 times the message's
  airtime, about 8 instead of 5 seconds on SF7 / 62.5 kHz), so fewer floods go out before the first can be
  answered, and fewer messages show as failed when their acknowledgement was still on its way.

All of this works with any MeshCore node on the other side; nothing changes on the air or in the app.

## Two apps at once

BLE, USB and Wi-Fi apps can be connected to a companion together. A program that kept the USB port open without
reading it (a terminal, a script) could make the phone app on Bluetooth receive the same message over and over,
or stall. Now **a reply goes to the app that asked for it**; any other connected app gets a copy if it has room.
Messages and other notices still go to every app.

## Fixes

- **Room server:** a request that arrives twice is answered once, as on a repeater.
- **Repeater and room server:** when every slot of the access list holds an admin, a login from a new key is
  refused; before, it silently replaced the last admin.
- **Repeater:** `setperm` with an empty or one-character key removed the first entry of the access list. It now
  changes nothing.
- **Repeater:** a login with the guest password no longer lowers a client that `setperm` gave a higher role.
- **SX1262 boards:** the receiver fix for strong signals on nearby frequencies (register 0x8B5), which only some
  Heltec and RAK 1 W boards had, is now on for every SX1262 board, as in MeshCore 1.19.
- **GPS guard:** a position off the globe (latitude beyond 90 degrees, longitude beyond 180), which a garbled
  sentence can carry, is rejected.
- **Messages and commands that are not valid UTF-8 text are dropped**, as MeshCore 1.19 does. A repeater or room
  server shows them as error flag 0x100 in its stats.

## New

- **nRF52 over-the-air update with the [GDFU bootloader](https://github.com/jbrazio/gdfu-bootloader):** on a node
  running it, `start ota` reboots into its radio update mode and replies with the ID the bootloader announces.
  Thanks to **João Brázio** ([@jbrazio](https://github.com/jbrazio)).

- **Read-only password for repeaters** (`set ro.password`), from MeshCore 1.19: a login with it gets the read-only
  role. Like a guest login it is kept in memory only, and it never pushes a saved client out of the access list.

## Command changes

Details in [CLI_commands.md](../docs/CLI_commands.md).

| Command | Change |
|---|---|
| `start ota` | nRF52 with the GDFU bootloader: replies `OK: 0x<target id>` and reboots into its radio update mode |
| `set ro.password [<pwd>]`, `get ro.password` | New: the repeater's read-only password; no value turns it off |
| `password`, `set guest.password` | The admin, guest and read-only passwords must differ: `Error, must differ from ...` |
| `gps guard` | New rejection reason `rej coord` |
