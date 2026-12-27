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
- **D4.** The table is kept in `/lfs/repeater/filter` (version 3, ages not clock times, so time switched off does
  not count), saved within 60 s of a pair dying or reviving and every 6 h otherwise. A file in any other format is
  rewritten empty once; `filter clear` empties it.
- **D5.** The thresholds are fixed constants, not settings.
- **D6.** The earlier unannounced filter (repeater blacklist, source rules, hourly request limit) is removed.
- **D7.** (2026-12-17) Sweepers. Each requester (REQ source byte, ANON_REQ 4 key bytes) is also followed across
  all its targets: 16 requests to at least 8 different targets over at least 2 h with no reply to it make it a
  sweeper, and then one of its requests per 60 min is forwarded, whatever the target. Requests to a target that has
  answered it (and is not dead) still pass; a RESPONSE, PATH or TXT_MSG to its first key byte from a target in its
  target set clears it. 16
  requesters of 16 B, RAM only; the one with the fewest unanswered requests makes room; forgotten after 24 h
  unheard. A switch of its own, `filter sweepers on|off` (pref `fwd_sweep`), on by default; `filter off` stops
  both rules; `filter clear` empties both tables.
- **D8.** (2026-12-27) A pair that has been answered is dead only after 7 days without a reply (still at least 8
  requests), instead of 2 h. Requests carry no proof of their sender, so anyone can send some in another node's name;
  the replies that renew the 7 days come from the target. The mark is stored with the pair (file version 3) and goes
  when the pair leaves the table. Pairs never answered, and sweepers (D7), keep their rules.

## Consequences

- Replayed through the production code: 12.9 % of all airtime cut; 1.3 % of answered requests (122 in 19 pairs,
  mostly the pollers themselves) wait up to an hour for the next probe; nothing is lost outright. With a simulated
  reboot every 6 h the cut is the same.
- D8, replayed on a third database (2026-12-04 to 12-20, 10,476 answered requests; one repeater hearing everything, both
  rules on): airtime cut 17.6 % -> 17.35 %, answered requests held 2.6 % -> 1.2 %, pollers that never get an answer
  held exactly as before. A poller that did get an answer once goes on for 7 days after it.
- It narrows "a repeater forwards every flood once": a dead pair's or a sweeper's requests are refused. Every other flood is
  still forwarded once.
- About 2 KB of RAM on repeater and forwarder builds (the LoRa-E5 mini repeater has the least room); one flash
  block for the file; about 4 routine writes a day plus one per minute with deaths or revivals, wear-levelled by
  LittleFS.
- An operator sees the pollers (`filter dead`, `filter top`) without packet captures.
- 1-byte hashes collide: a dead REQ pair can merge two requesters that share both bytes, and a reply for one
  revives both (in the cautious direction).
- Sweepers (D7): the pair rule cannot hold a requester that asks each of many targets less than once an hour. In a
  second database (2026-11-30 to 12-17) `bf` sent 5,565 flood REQs to 196 targets, none answered, about 370 a day,
  each target every 10 h at the median: the pair rule took 18 % of it, D7 76-77 %. Idealised replay of all flood
  requests: requests refused 41.9 % without D7, 52.2 % with it; answered requests held 222 without, 229 with (of
  11,313), the extra ones from requesters sharing the sweeper's 1-byte hash. Only a reply from a target it asked clears a
  sweeper (2026-12-17, after another node with `bf`'s hash chatting with a third node cleared `bf` on air for
  3 hours): `bf` 79 %, answered requests held 231. 1.1 KB of flash
  and 256 B of RAM on repeater builds (rak4631 and LoRa-E5 mini alike).
