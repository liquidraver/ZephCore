# ADR 0018 — Repeaters back off from request pairs that never get an answer

Status: accepted (2026-12-15)

## Context

A CoreScope packet database (2026-11-28 to 12-14, 246k packets, 29 observers in HU/SK/AT) shows flood requests
(REQ 22 %, ANON_REQ 12 % of airtime) as the largest load after channel text. Requests between a (requester,
target) pair that never got a single reply in 16 days were 14.3 % (REQ) and 7.4 % (ANON_REQ) of all airtime; the
top 10 pairs alone 13.4 %. They are automated pollers and login loops (every 3 s to every 15 min) whose target is
gone, or silently drops them (an Arduino companion whose clock stepped back, upstream #3631; a guest login lost at
a repeater reboot). Rate alone does not separate them from people: answered pairs burst as hard (p99 20 per 10
min). Whether a reply ever comes back does.

Upstream (meshcore-dev/MeshCore, checked 2026-12-15) has no repeater rule for this. Nearest: #3794 (hop limit per
payload type, 5 for requests: 21.9 % of airtime here, but at least 8 % of real conversations span 6+ hops and could
no longer log in), #1502 (token bucket per sender byte), #3278 / #3788 / #3450 (load or airtime budgets), #1031
(the "zombie harvester" problem statement). The earlier unannounced repeater filter (hand-written source rules, repeater blacklist, per-pair hourly limit)
needed an operator to find each poller and caught pollers spread over targets badly.

## Decision

- **D1.** A repeater (and forwarder) tracks flood REQ and ANON_REQ per pair: REQ by (source byte, destination
  byte), ANON_REQ by (4 bytes of the sender key, destination byte). A RESPONSE, PATH or TXT_MSG from the target to
  the requester, flood or direct, resets the pair. After 8 unanswered requests spanning at least 2 h the pair is
  dead: one request per 60 min is forwarded (the probe that finds a target come back), the rest are refused.
  DMs, channel traffic, ACKs, PATH, adverts, direct packets and requests addressed to this node are never refused.
- **D2.** On by default (`filter on|off`, pref `fwd_filter`). Off only stops the refusals: the table keeps
  growing and is used as soon as the filter is on again.
- **D3.** 128 pairs (16 B each, 2 KB); full table evicts the least worth keeping (live pairs and dead pairs idle 6
  h before recently heard dead ones, then lowest streak + hourly-halved request count, then longest unheard). A
  pair unheard for 7 days is forgotten.
- **D4.** The table is kept in `/lfs/repeater/filter` (version 2, ages not clock times, so time switched off does
  not count), saved within 60 s of a pair dying or reviving and every 6 h otherwise. A file in any other format is
  rewritten empty once; `filter clear` empties it.
- **D5.** The thresholds are fixed constants, not settings.
- **D6.** The earlier unannounced filter (repeater blacklist, source rules, hourly request limit) is removed.

## Consequences

- Replayed through the production code: 12.9 % of all airtime cut; 1.3 % of answered requests (122 in 19 pairs,
  mostly the pollers themselves) wait up to an hour for the next probe; nothing is lost outright. With a simulated
  reboot every 6 h the cut is the same.
- It narrows "a repeater forwards every flood once": a dead pair's requests are refused. Every other flood is
  still forwarded once.
- About 2 KB of RAM on repeater and forwarder builds (the LoRa-E5 mini repeater has the least room); one flash
  block for the file; about 4 routine writes a day plus one per minute with deaths or revivals, wear-levelled by
  LittleFS.
- An operator sees the pollers (`filter dead`, `filter top`) without packet captures.
- 1-byte hashes collide: a dead REQ pair can merge two requesters that share both bytes, and a reply for one
  revives both (in the cautious direction).
