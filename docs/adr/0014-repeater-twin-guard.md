# ADR 0014 — A repeater does not re-flood a damaged copy of a flood it forwarded

Status: accepted (2026-11-25)

## Context

- The LoRa payload CRC leaves the last two payload bytes weakly protected: it is CRC-16 over the other bytes,
  XORed with those two, so an error there passes when the matching CRC bits flip too. Radios on every firmware
  report such frames as good; it happens most on weak links when another frame overlaps the end.
- A changed payload has a new packet hash, so each damaged copy is flooded mesh-wide as a new packet. Recipients
  drop it on the MAC check; the airtime is spent. Measured: about 10% of a busy repeater's distinct forwards here,
  12-13% of all airtime on the UK mesh.
- The radio cannot be made to catch these, and a key-less check that would (a CRC repeaters can verify) needs a
  packet-format change. A repeater can only stop spreading them.
- Upstream MeshCore has no fix (issue 1386 closed stale). MeshOS Repeater 1.6.2 ships a key-less near-duplicate
  guard (40 payloads, 3 minutes, 24 bits) and a MAC check on keyed channels.

## Decision

- A ZephCore repeater does not forward a flood of an encrypted payload type (REQ, RESPONSE, TXT_MSG, GRP_TXT,
  GRP_DATA, ANON_REQ, PATH) when a payload it forwarded in the last 60 s has the same type and length, differs in
  1 to 24 bits, and was received at least twice on paths without its own hash. Amended 2026-12-16: the bits must lie
  in the last 20 bytes and the bytes before them must be identical (compared by CRC-32), so a slot does not hold the
  whole payload.
- The forwarded version must have been heard twice so that a node whose own first copy was damaged (heard once)
  never refuses the genuine packet.
- On by default; `set twin.guard off` turns it off. Refusals are counted (`get twin.guard`) and, in packet-logging
  builds, printed as `TWIN` lines.
- No MAC check on the Public channel, and not proposed upstream for now.
- "Forward once" is unchanged: the packet has already gone out from this node; only a second, damaged copy is not
  sent.

## Consequences

- A damaged copy dies one hop from where it was made, wherever a ZephCore repeater that heard the original twice
  hears it. Replay of 16 days of station logs: about 430 refusals a day at a busy repeater; on the Public channel
  every refused copy failed its MAC and no genuine message was refused.
- About 510 bytes of RAM in repeater and forwarder builds (a 16-entry ring of a CRC-32 of the payload up to its last
  20 bytes, plus those 20 bytes; 3 KB with whole payloads until 2026-12-16); nothing in companion, room server or
  observer.
- Behaviour differs from upstream MeshCore repeaters, which still flood every damaged copy.
- Not caught: copies whose length changed, damage that reached the node before any intact copy and was heard twice,
  and (since 2026-12-16) damage further than 20 bytes from the end of the payload, about 2% of twins in the
  replay. The damage itself still happens; only its spread is cut.
