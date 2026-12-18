# ZephCore 1.19.2-zephcore

Replies come back sooner, and repeaters also hold back tools that sweep through many nodes without ever getting an
answer.

> [!NOTE]
> A normal upgrade keeps your identity, settings, contacts and phone pairing.

---

## Replies without a fixed wait

A node no longer waits a fixed time before answering. Message ACKs (MeshCore waits 0.2 s), login and request
responses (0.3 s), CLI replies to a remote admin (0.6 s, 1 s on a sensor) and the path returned after a flooded path
(0.5 s) are queued at once; listen-before-talk and the transmit queue decide when each goes on air, as for any other
packet. A CLI reply still goes out after its ACK. This applies to companions, repeaters, room servers and sensors.

## GDFU proxy from the running firmware

On an nRF52 board with the GDFU Companion Bootloader, `start gdfu.proxy` reboots into its GDFU proxy, so the board can update other nodes over the radio from the GDFU app without a button press. The proxy returns to ZephCore on its own. On the Wio Tracker L1 the System > Device item reads "GDFU proxy" and does the same. Other bootloaders refuse the command and nothing reboots.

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
