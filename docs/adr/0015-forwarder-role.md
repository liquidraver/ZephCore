# ADR 0015 — Forwarder role: two radios, one node, forward only

Status: proposed (2026-11-28)

## Context

Neighbouring MeshCore networks often run different radio settings (for example 869.432 MHz SF7 and
869.618 MHz SF8 on either side of a border). Today they are joined by
[meshcore-forwarder](https://github.com/recrof/meshcore-forwarder): a Linux host with two KISS modems that
forwards raw packets between them, with a JS filter. That needs a host and two boards, and the bridge adds no hop,
so every direct packet has to be forwarded blindly for return paths to work. It also cannot be administered over
the air.

A single nRF52840 can drive two SX126x radios (rak4631 + RAK13300 in the IO slot). Zephyr's native SX126x driver
instantiates per devicetree node; each instance runs its DIO1 work queue on a stack of its own (the SX126x, LR11xx
and LR20xx drivers once shared one file-scope stack, which left the first radio deaf).

MeshCore's own "repeater bridge" repeats on both sides. That is not what is wanted here, and the name would mislead,
so this role is the **forwarder**.

## Decision

`CONFIG_ZEPHCORE_ROLE_FORWARDER`, gated on `$(dt_alias_enabled,lora1)`:

- **Forward, never repeat.** A packet received on side X may be transmitted on side Y; it is never retransmitted on X.
  `Dispatcher::queueRetransmit()` hands every `ACTION_RETRANSMIT*` packet to the other side; forwarded ACKs go
  through `Mesh::routeDirectRecvAcks()`. The forwarder appends its hash like a repeater, so a crossing is one hop and
  replies route back through it.
- **One node.** Both sides share the identity, the dedup table (`SimpleMeshTables`), the ACL, regions, transport
  keys, the flood blacklist (`FwdFilter`), the twin guard (`TwinGuard`, ADR 0014), the failed-login limiter, the failed-datagram budget (`Mesh::macFails()`), mesh time sync and the neighbour table (`RepeaterShared`). The shared dedup
  table is what stops a forwarded flood that echoes back from the far side.
- **Per side:** name, radio preset, TX power, duty cycle, timing, CAD/LBT, RX gain and duty cycle, advert intervals,
  path hash mode (`forwarder::copySharedPrefs()` lists them), and each side's `Mesh`/`Dispatcher`, send queue,
  contention estimate and radio statistics. Adverts go out on their own side only, signed with that side's name, as
  `ADV_TYPE_REPEATER`: no new node type on the air.
- **Forwarding decision**, in order: the repeater's `allowPacketForward()` checks (hop limits, region,
  `loop.detect`, blacklists, twin guard); a direct packet whose next hop matches a neighbour heard on the arrival
  side and none heard on the other side does not cross (it matched our 1-byte hash by collision); then the `fwd`
  rules: ordered, first match wins, `default deny` shipped. The last two run inside `allowPacketForward()` through
  `roleAllowsForward()`, before it records the packet (request limit, twin guard), so a refused packet leaves no
  trace. Fields: `route=` (`flood`, `uflood`, `tflood`, `direct`), `type=`, `region=` (as `RegionMap`: `#name` or a
  bare name is the public hashtag key, `$name` a private region from the map), `channel=` (`#name` or a 32-hex-char
  key; hash byte, then MAC), `hops<=`.
- **Delay on the transmitting side.** The side that transmits draws the forward delay from its own LBT slot window
  (`getCADFailRetryDelay()`: its SF/BW, its contention estimate) and records the retransmit in its own
  `ContentionTracker`, so the echoes it hears count. The draw is not anchored to a reception end: no node on that
  side heard the packet arrive. The receiving side's flood path still calls `trackRetransmit()`; the dupes it then
  hears from its own repeaters keep its estimate warm, as passive tracking would.
- **Cross-radio RX hold.** A side holds its transmit while the other radio has a preamble or header in progress
  (`Dispatcher::holdTxForOtherRadio()`, `LoRaRadio::isReceivingPacket()`), for at most one maximum-length packet's
  airtime at the other side's settings. The hold is checked before the own-radio RX gate, so it never counts toward
  the stuck-radio recovery. It does not help when the other radio starts receiving during a transmit.
- **ACL clients** remember the side their `out_path` was learned on (`RepeaterShared::client_side`); a request from
  the other side forgets that path, so the reply is routed from the side it came in on.
- **Storage.** Side a keeps `/lfs/repeater/prefs.json`. Side b is `/lfs/repeater/prefs_b.json`, the same format
  (`serverPrefsToJson`), loaded over a copy of side a. The `prefs.json` format does not change, and nothing is added
  to the frozen legacy prefs (`PrefsCodec`). The rules are `/lfs/repeater/fwd`, a versioned blob written by atomic
  replace.
- **Migration.** A repeater (or room server) reflashed as a forwarder keeps its volume (same role data directory),
  identity, ACL and regions; its prefs become side a. Side b starts as a copy of side a named `<name>-B`, so both
  radios are on side a's preset until side b is set. `fwd` starts as `default deny` with no rules: nothing crosses
  until the operator adds rules.
- **CLI.** Side IDs are fixed to hardware: `a` = `lora0`, `b` = `lora1`. Over LoRa an unsuffixed per-radio key is the
  side the admin is logged in through, `.peer` the other, `.a`/`.b` absolute. Over serial a per-radio key needs
  `.a`/`.b` and an unsuffixed one is refused with the disambiguation; `advert` and `clear stats` without a suffix act
  on both. A shared key refuses a suffix. Shared settings are copied to the other side on every save.

## Consequences

- A forwarder does not repeat on either network. A site that swaps its repeater for a forwarder loses local
  repeating; nodes that only heard that repeater are cut off.
- Two networks also joined elsewhere see one contact under two names, the two sides' adverts.
- With `default deny`, unscoped adverts do not cross; the far side is learned from region-scoped adverts or
  traffic.
- Two same-band radios in one enclosure desense each other; the RX hold covers only one direction of that.
- The neighbour check only catches collisions with nodes heard by zero-hop advert. With 2- and 3-byte path hashes
  collisions mostly disappear, but the forwarder cannot choose the hash size other nodes use.
- Mesh time sync runs on both sides over the shared state; a step taken by one side does not reset the other side's
  rate limiters.
- The shared packet pool serves both radios (`CONFIG_ZEPHCORE_PACKET_POOL_SIZE`, 48 for this role).
