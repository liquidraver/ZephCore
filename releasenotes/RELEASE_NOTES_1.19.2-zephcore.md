# ZephCore 1.19.2-zephcore

Replies come back sooner, and repeaters also hold back tools that sweep through many nodes without ever getting an
answer.

> [!NOTE]
> A normal upgrade keeps your identity, settings, contacts and phone pairing.

---

## Wio Tracker L1 Pro 1W: transmit power was set too high

> [!IMPORTANT]
> Update this board, or run `set tx 12` until you do.

The node drove the power amplifier with 22 dBm. The module maker recommends at most 12 and warns that more than 15 can
destroy it. The setting is now 12 at most, which gives about 28 dBm at the antenna. A higher value you saved is lowered by the
update. Only the L1 **Pro 1W** is affected, not the Wio Tracker L1 or L1 Pro.

## Replies without a fixed wait

A node no longer waits a fixed time before answering. Message ACKs (MeshCore waits 0.2 s), login and request
responses (0.3 s), CLI replies to a remote admin (0.6 s, 1 s on a sensor) and the path returned after a flooded path
(0.5 s) are queued at once; listen-before-talk and the transmit queue decide when each goes on air, as for any other
packet. A CLI reply still goes out after its ACK. This applies to companions, repeaters, room servers and sensors.

## Repeaters waiting in a crowd keep their place

When a repeater waits for a quiet moment to forward and another node starts sending first, it no longer starts its
wait over from scratch. It keeps the part it had left and continues once the channel is free again, so a repeater
that has already waited through several packets goes before nodes that have just started waiting. In busy areas
this shortens typical forwarding delays. It still never transmits over a packet it can hear.

## Fewer needless waits before sending

- **A waiting packet no longer misses its turn.** If a node queued a second packet while one was waiting, the first could stay behind for up to 15
  seconds on a quiet channel. A repeater's `advert` sent by remote command was the clearest case.
- **Power-saving reception (`set rxduty 1`) on SX1262 boards** no longer adds a wait when a packet is due while the radio naps. It wakes up and sends.
- **SX1262 boards start sending 5 to 10 ms sooner**, on every attempt.
- **Another 5 ms on 15 boards, and fewer collisions between them.** They waited 10 ms for the radio's crystal where 5 is enough. In that time a neighbour
  could start sending as well. Boards: Station G2, LilyGo T-Echo, T-Impulse Plus and T-LoRa C6, Seeed XIAO with the Wio-SX1262 (ESP32-S3, C3, C6, nRF54L15,
  MG24), ThinkNode M1 and M6, ProMicro SX1262, Ikoka Nano 30 dBm, muzi works R1 Neo, and the ESP32-S31 Function CoreBoard.

## Fewer lost floods where two repeaters relay for a node

When two repeaters forward the same packet, each waits a random number of short slots first. If both picked the same
slot they sent at once, and a node that can only hear those two lost the packet: about one flood in ten. The
smallest choice of slots is now wider, which makes this one in sixteen, at the cost of a few tens of milliseconds per
forward on quiet repeaters. Busy repeaters already used a wider choice and are unchanged.
Thanks to [@xejarque](https://github.com/xejarque) for the report and the reproduction ([#137](https://github.com/liquidraver/ZephCore/issues/137)).

## A better receiver fix on SX1262 boards

Strong signals on nearby frequencies can lock up the SX1262's receiver. Since 1.19.0 every SX1262 board has carried a
fix for that (register `0x8B5`). This version replaces it with another one (register `0x8A3`), which also prevents the
lockup and lets the gain follow smaller changes in signal level. In bench tests with a strong signal nearby, boards
received clearly more of the weaker packets. On a quiet channel we saw no difference, and three repeaters on
high sites receive about as well as before.

The older workaround, which recalibrated the radio after a long silence and each time power-saving
reception (`set rxduty 1`) started, is no longer needed and is gone. `get agc.reset.interval` now answers
`Removed - AGC reset not needed`.

## Radio calibration follows the temperature on SX1262 boards

When the board's temperature has moved by 5 °C, SX1262 nodes now recalibrate the receiver's image rejection and the
timer behind power-saving reception (`set rxduty 1`). Before, that happened only at boot or when the radio settings
changed. It pauses reception for a few hundredths of a second and never interrupts a packet. LR1110 and LR2021 boards
already did this, but skipped it for as long as they transmitted at least once a minute; that is fixed. Boards without
a temperature sensor in the processor, such as the classic ESP32 ones and the LoRa-E5, still calibrate only at boot.

## Power-saving reception no longer goes deaf

With `set rxduty 1`, an LR1110 board (T1000-E and others) could stop hearing anything for 12 seconds or more: a
command that reached the radio just as it fell asleep between two listening windows left it asleep. SX1262 and LR2021
boards could ignore the command in the same moment and carry on in the wrong mode. All now notice and repeat it at once.

## Companions store 250 contacts

The limit was 350 on most boards. If you have more than 250, the update keeps your favourites and the contacts heard most recently, and drops
the rest. **Mark the ones you want to be sure of as favourites before updating, or export them in the app.** Dropped contacts come
back when their next advert is heard. The XIAO ESP32-C3 (300), XIAO ESP32-C6 and T-LoRa C6 (270) now have 250 as well. nRF54L boards and Linux nodes
keep their higher limits, and small boards their lower ones.

## Listening again right after sending

After sending a packet, a node that was busy with something else, such as saving a setting, went back to listening only when
that was done, up to a third of a second later. A quick answer could be missed. It now listens again within a few milliseconds,
whatever else it is doing. This applies to every board and role.

## A stuck transmit no longer silences the node

If the radio never reported the end of a transmit, the node neither heard nor sent anything until it was restarted. It now
gives up after a short wait, goes back to listening, and sends the packet once more if it had not gone out. This applies to
SX1262, LR1110 and LR2021 boards.

## GDFU proxy from the running firmware

On an nRF52 board with the GDFU Companion Bootloader, `start gdfu.proxy` reboots into its GDFU proxy, so the board can update other nodes over the radio from the GDFU app without a button press. The proxy returns to ZephCore on its own. On the Wio Tracker L1 the System > Device item reads "GDFU proxy" and does the same. Other bootloaders refuse the command and nothing reboots.

## ESP32 nodes can be updated by radio

`start gdfu` puts an ESP32 repeater (S3 or C-series with an SX126x) into a mode that receives new firmware
over radio from a GDFU proxy, as nRF52 boards with the GDFU bootloader do. Use the `-gdfu.zip` file for your board; a
file for another board is refused. The mesh is off meanwhile, and an interrupted update leaves the current firmware in
place. As with the other update methods the file is not signed, so use it only when you are ready to send the update.
`start ota` works as before. Companions do not have `start gdfu`; they update as before.

## Repeaters also hold back sweepers

Since 1.19.1 a repeater relays only one request per hour between a requester and a target that never answers. A
tool that sweeps through many targets, asking each only now and then, slipped past that: no single pair was ever
held back. A repeater now also follows each requester across all its targets. One that has sent 16 requests to at
least 8 different targets over at least 2 hours, without a reply from any of them, gets one request relayed per
hour, whatever the target.

- **Requests to a target that has answered it** still pass, and **a reply from one of the targets it asked** ends
  the hold at once. Messages between other nodes that happen to share its short hash do not.
- **On by default.** `filter sweepers off` turns off only this part; `filter off` still turns off the whole
  filter. The setting is kept across restarts.
- **`filter dead`** lists sweepers first, as `bf>* u212 3m` (requester, requests without a reply, last heard), and
  **`filter`** shows how many there are and how many of their requests were held back. `filter clear` forgets them
  with the pairs.
- A repeater follows 16 requesters, in memory only: after a restart it finds a sweeper again within about 2 hours.

## Requests that get answers are not held back

A repeater that saw 8 requests go unanswered over 2 hours held back that requester and target, even if the target
had answered before. Someone sending requests in another node's name could use that to block it. Once a repeater has
heard the target answer, it now holds the pair back only after 7 days without a reply. Tools whose target never
answers are held back after 2 hours, as before.

- After the update a repeater starts with an empty list of pairs (`filter dead`, `filter top`) and learns them again
  within a few hours.

## Low-battery mode for repeaters

A solar repeater that runs its battery flat can stay dead even after the sun has charged it again. Repeaters, room
servers, sensors and forwarders can now save the battery before it gets that far. **It is off by default**; turn it on
with `set lowbatt on`.

- **Eco**, below 3.3 V: GPS, LEDs and repeating are switched off. The node still listens, so you can log in to it.
- **Hibernate**, below 3.2 V: the radio is off too, and the node checks the battery every 10 minutes. You cannot reach it
  over LoRa until it is back.
- **Back to normal** at 3.6 V, with your settings as they were.
- **`set eco on`** puts a node into eco by hand, with the automatic mode on or off. It ends at 3.6 V too, or with
  `set eco off`.
- **`set lowbatt.mv <eco> <sleep> <resume>`** changes the limits, for example for LiFePO4 cells. `get lowbatt` shows them
  with the present voltage.

Weeks without sun can still empty the battery completely.

## Sharing a contact no longer risks a crash

Sharing a contact from the app, the node's own included, could corrupt memory on a companion when the name was long or
the advert large. The neighbour list on the joystick screens had a smaller fault of the same kind. Both are fixed.

## Settings and contacts changed on the joystick screens are kept

On boards with the joystick interface (Wio Tracker L1 and L1 Pro 1W, GAT562, ThinkNode M9) several changes were lost at the next
restart: the node name, the telemetry permissions, an edited path, a favourite, a deleted contact, a repeater added from the
discover list and a joined #channel. They are now saved, and a new node name reaches Bluetooth at once. Three related fixes:

- "Join #channel" adds the `#` if you leave it out. Before, the channel got a key nobody else uses. If you joined one
  that way, join it again.
- Clearing a contact's path in the path editor now makes the node look for a new one; before, it tried to reach the
  contact directly.
- The path editor refuses letters that are not hexadecimal.

## Joystick screens: messages, private channels and the alarm

- **Logging in to a repeater from the screen works again.** Since the late-September versions it always ended in "Login timeout",
  whatever the password.
- **Sent messages stay in the chat.** Before, a message disappeared from the contact's chat as soon as it was delivered or had
  failed. The detail view shows `sent+` when it was delivered and `sent?` when no answer came.
- **"Delivered" is right more often.** A late confirmation of an earlier try now counts. Before, it was ignored, the message
  was shown as failed, and the contact's known path was thrown away.
- **Private channels work.** "Join private" asks for the name and then the 32-digit key. "Create private" makes a new
  channel and shows its key so that you can pass it on. Write it down: the screen does not show it again, but the phone app
  can.
- **The countdown alarm always sounds**, also with the screen off or locked, or after you leave the countdown.
- Message times follow the time zone (`set tz.offset`), the GPS heading no longer jumps when it passes north, and
  the repeater admin screen ignores answers from other nodes.
- The "Settings" entries in Contacts and Advert, which did nothing, are gone.

## A full message queue no longer skips a message

A companion keeps messages while no app is connected. If that queue was full and another message arrived while the app was
fetching them, one message was thrown away without ever reaching the app. That is fixed.

The queue also holds more: 256 messages of full length as before, but short ones now take only the room they need, so with
everyday messages about twice as many fit.

## Deleting a contact no longer stops the node for seconds

After deleting a contact near the top of a long list, the node stopped for several seconds while it saved the list, and in a busy
mesh it could miss messages. It now saves in small steps, each well under a second, and handles messages in between.

## Client lists and regions survive a power cut

Repeaters, room servers and sensors deleted the old client list or region list before writing the new one, so losing power at
that moment lost all of it. The old list now stays until the new one is completely written. A change to the client
list in the last five seconds before a `reboot` or power-off is also no longer forgotten.

## Long answers over many hops arrive

A repeater with many neighbours, asked for them from 12 or more hops away, could send nothing at all: the list and the path
of the request together did not fit into one packet. The same happened to long access lists, owner texts and telemetry, on
room servers and sensors too. They now send as much as fits, and the app can ask for the rest of the neighbours.

## The duty-cycle limit also holds for relayed requests

A node that has used up its duty cycle (`set dutycycle`, 10 % by default) stops sending until it has recovered. Requests, their
replies and logins were exempt so that the node can still be managed, but that included everything it relayed for
others. Now only its own are exempt; relayed ones wait for a few seconds like any other packet.

## WiFi companions: a new connection takes over

When a phone left the WiFi without closing its connection, a WiFi companion went on waiting for it and nobody else could
connect. A new connection now replaces the old one, as in MeshCore. An app that stops reading also no longer
freezes the companion for a few seconds.

## Settings that cannot work are refused

- `set lat` and `set lon` accept only numbers in range; before, a typing mistake silently stored 0. `set int.thresh`
  accepts 0 to 255.
- A WiFi name longer than 32 characters, or a password that is not 8 to 63 characters long, is refused with the reason;
  before, the node kept trying to connect without success.
- A node name with a `"` in it no longer breaks what observers and uplink repeaters publish over MQTT.

## Regions and clients on repeaters

- On a forwarder, `region default` now applies to both radios at once, and deleting a client no longer mixes up
  over which radio the others were last reached.
- Removing the default region with `region remove` ends its use at once instead of at the next restart.

## Bluetooth: no more disconnects on nRF52 boards with a poor clock crystal

On nRF52 and nRF54L companions whose small clock crystal is far off, the app connected, synced, lost the link about five seconds later and started
over. The node now allows for a much less exact crystal. The app's settings and the connection timing are unchanged.

A companion could also restart by itself ("Restarted: SOFTWARE") when the phone went silent for a few seconds while the Bluetooth
connection was in its fastest mode. That is fixed on all nRF52 and nRF54L boards.

## Smaller fixes

- With `set multi.acks 1` on several repeaters, each ACK was relayed twice over. The two copies now count as one, as in MeshCore.
- A flood that has travelled 63 hops is no longer passed on. The next hop made it look new, and it could start over.
- A repeater no longer answers a malformed request for its regions, owner or clock with a flood.
- KISS modem: the AGC reset commands (`0x1C`, `0x1D`) are gone from the protocol, as in MeshCore, and answer `UnknownCmd`.
- `set name` changes the Bluetooth name at once, without a restart.
- A paired device can no longer overwrite the node's Bluetooth name.
- The nRF52 formatter files no longer mistake the radio of a RAK3401 1W for a flash chip, which made them end with an error.
- Automatic listen-before-talk tuning (`cad.auto`) works at every `probe.interval`. From about 90 seconds up it silently stopped adjusting.
- `set radio.rxgain` always takes effect at once. Sent while the node was transmitting, it was answered with OK but ignored until
  the next restart.
- `start gdfu` now switches the GPS off while it waits for the update, as intended.
- After a crash, ESP32 boards also report where it happened in `get pwrmgt.bootreason`; before, they often reported nothing, and the
  ESP32-S3 never the address.
- Power-off now also cuts supplies that stayed on: the radio supply on the GAT562 30S and the Wio Tracker L1 Pro 1W, the
  peripheral supply on the T-Echo, the display supply on the Heltec T114, T1 and T096, and the T096's amplifier supply. A node that
  is switched off drains its battery more slowly.
- The battery voltage of the RAK3401 1W reads 1.6 % lower (about 65 mV on a full battery) and now matches the RAK4631, which has
  the same circuit; the GAT562 30S reads 0.4 % lower. A value set with `set adc.multiplier` is not changed.
- On boards without a display the node no longer writes to a fixed I2C address where a display might have been.
- The app gets longer telemetry and status answers from other nodes: they were cut at 120 bytes, now 168 fit.
- Importing a contact that you had shared and then deleted works again. Before, the app reported success but the contact did not appear.
- Importing a private key into a companion no longer loses contact changes made in the last few seconds before it.
- The ages in a repeater's neighbour list no longer jump when GPS, the internet or `time` sets the clock.
- On the RAK4631 and the GAT562 30S the processor talks to the radio eight times faster, as on the other nRF52 boards.
- Observers accept `set freq` from 150 to 2500 MHz and `set sf` from 5, like the other roles, and have more stack in reserve.
- On first boot a node no longer makes an identity if the hardware random generator is stuck and no second source works: it restarts
  and tries again. On ESP32 that check could not trigger before.
- A room server no longer rewrites its client list when someone who is not an admin logs in.
- Native Linux: the radio's reset and chip-select lines no longer pulse low for a moment when the program starts.

## USB console of ESP32 boards

On boards whose console is the ESP32's own USB port, anything sent while the board was starting left the console deaf:
no command was answered again, not even after a reset. It now answers what arrived during the start. On the same
boards a KISS modem could also hang for good once its receive buffer filled up; that is fixed too.
Thanks to [@xejarque](https://github.com/xejarque) for the cause, the fix and the hardware reproduction ([#136](https://github.com/liquidraver/ZephCore/pull/136)).

## First connection over USB after a fresh install

On a companion's first start, an app that opened the USB port right away could hang waiting for the node: the
start-up random-number report was printed into the same port and looked like a broken message to the app. The
report is no longer printed on boards where the console and the app share that port.
Thanks to [@xejarque](https://github.com/xejarque) for the report ([#138](https://github.com/liquidraver/ZephCore/issues/138)).
