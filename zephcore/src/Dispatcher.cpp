#include <mesh/Dispatcher.h>
#include <mesh/LbtBackoff.h>  // ZEPHCORE: slot fallback for the frozen backoff

// ZEPHCORE: packet logging (MESH_PACKET_LOGGING) lives in the roles' logRx/logTx
// hooks, see helpers/PacketLog.h.

#include <math.h>

// ZEPHCORE: log module backing MESH_DEBUG_PRINTLN (see MeshCore.h); snprintf for
// formatLbtStatus().
#include <stdio.h>
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(zephcore_dispatcher, CONFIG_ZEPHCORE_LORA_LOG_LEVEL);

namespace mesh {

#define MIN_TX_BUDGET_AIRTIME_DIV  2      // require at least 1/N of estimated airtime as budget before TX

// ZEPHCORE: no MAX_RX_DELAY_MILLIS (no score-based RX delay: the adaptive
// contention window replaces it), no MIN_TX_BUDGET_RESERVE_MS (the budget gate
// lives in checkSend() only), no NOISE_FLOOR_CALIB_INTERVAL (the radio schedules
// its own sampling, see maintenanceLoop()).

// ZEPHCORE: out-of-line constructor (upstream's is inline in the header).
Dispatcher::Dispatcher(Radio& radio, MillisecondClock& ms, PacketManager& mgr)
  : _radio(&radio), _ms(&ms), _mgr(&mgr)
{
  outbound = NULL;
  outbound_priority = 0;
  total_air_time = rx_air_time = 0;
  next_tx_time = 0;
  cad_busy_start = 0;
  lbt_busy_start = 0;
  lbt_next_warn = 0;
  lbt_streak_max = 0;
  lbt_refusals = 0;
  lbt_forced = 0;
  tx_hold = false;
  wait_rx_end = false;
  rx_end_seq_seen = 0;
  bo_busy_at = 0;
  bo_count_start = 0;
  tx_budget_ms = 0;
  tx_budget_frac = 0;
  last_budget_update = 0;
  duty_cycle_window_ms = 0;
  _err_flags = 0;
  radio_nonrx_start = 0;
  prev_isrecv_mode = true;
  cad_offset_shadow = 0;
  cad_offset_shadow_valid = false;
  n_sent_flood = n_sent_direct = 0;
  n_recv_flood = n_recv_direct = 0;
  _tx_queued_cb = NULL;
  _tx_queued_user_data = NULL;
  _wake_cb = NULL;
  _wake_user_data = NULL;
}

void Dispatcher::begin() {
  n_sent_flood = n_sent_direct = 0;
  n_recv_flood = n_recv_direct = 0;
  _err_flags = 0;
  uint32_t now = (uint32_t)_ms->getMillis();
  radio_nonrx_start = now;

  duty_cycle_window_ms = getDutyCycleWindowMs();
  tx_budget_ms = getMaxTxBudgetMs();
  tx_budget_frac = 0;
  last_budget_update = now;
  next_tx_time = now;

  _radio->begin();
  prev_isrecv_mode = _radio->isInRecvMode();
}

// ZEPHCORE: duty cycle as a percentage (upstream: getAirtimeBudgetFactor()).
uint8_t Dispatcher::getDutyCyclePercent() const {
  return 10;   // EU 868 default
}

uint32_t Dispatcher::getMaxTxBudgetMs() const {
  uint8_t duty_pct = getDutyCyclePercent();
  if (duty_pct == 0 || duty_cycle_window_ms == 0) {
    return 0;
  }
  return (duty_cycle_window_ms * (uint32_t)duty_pct) / 100U;
}

void Dispatcher::updateTxBudget() {
  uint8_t duty_pct = getDutyCyclePercent();
  if (duty_pct == 0 || duty_cycle_window_ms == 0) {
    return;
  }

  uint32_t now = (uint32_t)_ms->getMillis();
  uint32_t elapsed = now - last_budget_update;
  if (elapsed == 0) {
    return;
  }

  last_budget_update = now;
  uint32_t max_budget = getMaxTxBudgetMs();
  if (elapsed >= duty_cycle_window_ms) {  // a whole window refills everything
    tx_budget_ms = max_budget;
    tx_budget_frac = 0;
    return;
  }

  // Hundredths of a ms: the division's remainder carries to the next call.
  uint64_t credit = (uint64_t)elapsed * duty_pct + tx_budget_frac;
  tx_budget_ms += (uint32_t)(credit / 100U);
  tx_budget_frac = (uint8_t)(credit % 100U);
  if (tx_budget_ms >= max_budget) {
    tx_budget_ms = max_budget;
    tx_budget_frac = 0;
  }
}

// ZEPHCORE: no calcRxDelay() (see top of file).

uint32_t Dispatcher::getCADFailRetryDelay() const {
  return 200;
}
uint32_t Dispatcher::getCADFailMaxDuration() const {
  return 4000;   // 4 seconds
}

// ZEPHCORE: LBT starvation window (see onLbtRefused()) and the admin exemption
// from the duty-cycle gate (see txBudgetAllowsSend()).
uint32_t Dispatcher::getTxStarvationDuration() const {
  return 60000;
}

// ZEPHCORE: a backstop for a wedged radio, never tripped by traffic: every
// ended reception restarts the count, and the bound outlasts three
// maximum-length packets on slow presets (LLD 02 §19).
uint32_t Dispatcher::getRxStuckDuration() const {
  uint32_t three_max = 3 * _radio->getEstAirtimeFor(MAX_TRANS_UNIT);
  return three_max > 10000 ? three_max : 10000;
}

bool Dispatcher::isAdminPacket(const Packet* pkt) {
  uint8_t t = pkt->getPayloadType();
  return t == PAYLOAD_TYPE_REQ || t == PAYLOAD_TYPE_RESPONSE ||
         t == PAYLOAD_TYPE_ANON_REQ || t == PAYLOAD_TYPE_CONTROL;
}

void Dispatcher::loop() {
  // ZEPHCORE: noise-floor sampling, the radio stall watchdog and drift recal run
  // from maintenanceLoop() on their own deadlines, not on every loop() pass.

  if (outbound) {  // waiting for outbound send to be completed
    // ZEPHCORE: read isTxActive() BEFORE isSendComplete(): the radio publishes
    // completion before it drops isTxActive(), so "not active" here guarantees a
    // finished transmit is already latched and collected below.
    bool tx_active = _radio->isTxActive();
    if (_radio->isSendComplete()) {
      // ZEPHCORE: charge the COMPUTED airtime, not the wall-clock send time,
      // which includes blocking LBT and event latency (up to 8x in the field).
      uint32_t t = _radio->getEstAirtimeFor(outbound->getRawLength());
      MESH_DEBUG_PRINTLN("TX complete: air=%ums wall=%ums", t, (uint32_t)_ms->getMillis() - outbound_start);
      total_air_time += t;

      updateTxBudget();

      if (t >= tx_budget_ms) {
        tx_budget_ms = 0;
      } else {
        tx_budget_ms -= t;
      }

      _radio->onSendFinished();
      logTx(outbound, 2 + outbound->getPathByteLen() + outbound->payload_len);
      if (outbound->isRouteFlood()) {
        n_sent_flood++;
      } else {
        n_sent_direct++;
      }
      releasePacket(outbound);  // return to pool
      outbound = NULL;
    } else if (!tx_active && millisHasNowPassed(outbound_expiry)) {  // ZEPHCORE: only once the radio has concluded
      MESH_DEBUG_PRINTLN("%s Dispatcher::loop(): WARNING: outbound packed send timed out!", getLogDateTime());

      _radio->onSendFinished();
      logTxFail(outbound, 2 + outbound->getPathByteLen() + outbound->payload_len);

      // ZEPHCORE: the radio did not send it: back to the queue, once, with a
      // fresh channel check (upstream drops it). LLD 03 §38.
      noteTxAttempt(outbound, outbound->_zc_tx_retried ? "txfail-drop" : "txfail", 0);
      if (!outbound->_zc_tx_retried) {
        outbound->_zc_tx_retried = true;
        outbound->_zc_lbt_since = 0;
        _mgr->requeueOutbound(outbound, outbound_priority, futureMillis(0));
      } else {
        releasePacket(outbound);  // return to pool
      }
      outbound = NULL;
    } else {
      return;  // can't do any more radio activity until send is complete or timed out
    }
  }

  // ZEPHCORE: no inbound (delayed) queue.
  checkRecv();
  checkSend();
}

// ZEPHCORE: deadline-driven maintenance. The event loop calls
// msUntilNextMaintenance() after every pass and sleeps until the soonest deadline.
void Dispatcher::maintenanceLoop() {
  _radio->triggerNoiseFloorCalibrate(getInterferenceThreshold());

  // Radio stall watchdog (diagnostic only: raises ERR_EVENT_STARTRX_TIMEOUT,
  // surfaced in stats, telemetry, MQTT and the companion status frame). TX
  // counts as active; isTxActive(), never the consuming isSendComplete().
  bool is_active = _radio->isInRecvMode() || _radio->isTxActive();
  if (is_active != prev_isrecv_mode) {
    prev_isrecv_mode = is_active;
    if (!is_active) {
      radio_nonrx_start = (uint32_t)_ms->getMillis();
    }
  }
  if (!is_active && (uint32_t)_ms->getMillis() - radio_nonrx_start > RADIO_STALL_THRESHOLD_MS) {
    _err_flags |= ERR_EVENT_STARTRX_TIMEOUT;
  }

  _radio->cadMaintenance();    // adaptive CAD probing + staircase
  _radio->radioMaintenance();  // temperature-drift recal (sleeps the chip)

  // Surface CAD offset changes so the role persists them.
  int8_t cad_off = _radio->getCadOffset();
  if (!cad_offset_shadow_valid) {
    cad_offset_shadow = cad_off;
    cad_offset_shadow_valid = true;
  } else if (cad_off != cad_offset_shadow) {
    cad_offset_shadow = cad_off;
    onCadOffsetChanged(cad_off);
  }
}

uint32_t Dispatcher::msUntilNextMaintenance() {
  uint32_t now = (uint32_t)_ms->getMillis();
  uint32_t next = _radio->msUntilNextMaintenance();

  // The stall verdict is a latched bit; once raised its deadline is permanently
  // in the past, so stop reporting it or the loop would spin at its minimum.
  if (!prev_isrecv_mode && !(_err_flags & ERR_EVENT_STARTRX_TIMEOUT)) {
    next = maintenanceSooner(next, maintenanceUntil(now, radio_nonrx_start + RADIO_STALL_THRESHOLD_MS));
  }
  return next;
}

bool Dispatcher::tryParsePacket(Packet* pkt, const uint8_t* raw, int len) {
  if (len < 2 || len > MAX_TRANS_UNIT) return false;  // ZEPHCORE: bound the extent before reading
  int i = 0;

  pkt->header = raw[i++];
  if (pkt->getPayloadVer() > PAYLOAD_VER_1) {
    MESH_DEBUG_PRINTLN("%s Dispatcher::checkRecv(): unsupported packet version", getLogDateTime());
    return false;
  }

  if (pkt->hasTransportCodes()) {
    if (len < 6) return false;  // ZEPHCORE: header + two codes + path length
    memcpy(&pkt->transport_codes[0], &raw[i], 2); i += 2;
    memcpy(&pkt->transport_codes[1], &raw[i], 2); i += 2;
  } else {
    pkt->transport_codes[0] = pkt->transport_codes[1] = 0;
  }

  pkt->path_len = raw[i++];
  uint8_t path_mode = pkt->path_len >> 6;  // upper 2 bits (legacy firmware: 00)
  if (path_mode == 3) {   // Reserved for future
    MESH_DEBUG_PRINTLN("%s Dispatcher::checkRecv(): unsupported path mode: 3", getLogDateTime());
    return false;
  }

  uint8_t path_byte_len = (pkt->path_len & 63) * pkt->getPathHashSize();
  if (path_byte_len > MAX_PATH_SIZE || i + path_byte_len > len) {
    MESH_DEBUG_PRINTLN("%s Dispatcher::checkRecv(): partial or corrupt packet received, len=%d", getLogDateTime(), len);
    return false;
  }

  memcpy(pkt->path, &raw[i], path_byte_len); i += path_byte_len;

  pkt->payload_len = len - i;  // payload is remainder
  if (pkt->payload_len > sizeof(pkt->payload)) {
    MESH_DEBUG_PRINTLN("%s Dispatcher::checkRecv(): packet payload too big, payload_len=%d", getLogDateTime(), (uint32_t)pkt->payload_len);
    return false;
  }

  memcpy(pkt->payload, &raw[i], pkt->payload_len);

  return true;  // success
}

void Dispatcher::checkRecv() {
  // ZEPHCORE: drain the whole RX ring per call. The mesh thread wakes on a
  // k_event bit, and several arrivals coalesce into one wake.
  for (;;) {
    Packet* pkt;
    float score;
    uint32_t air_time;
    {
      uint8_t raw[MAX_TRANS_UNIT+1];
      int len = _radio->recvRaw(raw, MAX_TRANS_UNIT);
      if (len <= 0) {
        break;  // ring empty
      }
      logRxRaw(_radio->getLastSNR(), _radio->getLastRSSI(), raw, len);

      pkt = _mgr->allocNew();
      if (pkt == NULL) {
        MESH_DEBUG_PRINTLN("%s Dispatcher::checkRecv(): WARNING: received data, no unused packets available!", getLogDateTime());
        break;
      }
      if (tryParsePacket(pkt, raw, len)) {
        pkt->_snr = (int8_t)(_radio->getLastSNR() * 4.0f);
        score = _radio->packetScore(_radio->getLastSNR(), len);
        air_time = _radio->getEstAirtimeFor(len);
        rx_air_time += air_time;
      } else {
        _mgr->free(pkt);  // put back into pool
        continue;
      }
    }
    logRx(pkt, pkt->getRawLength(), score);   // hook for custom logging

    if (pkt->isRouteFlood()) {
      n_recv_flood++;
    } else {
      n_recv_direct++;
    }
    processRecvPacket(pkt);  // ZEPHCORE: always immediately (no score-based RX delay)
  }
}

void Dispatcher::processRecvPacket(Packet* pkt) {
  DispatcherAction action = onRecvPacket(pkt);
  if (action == ACTION_RELEASE) {
    _mgr->free(pkt);
  } else if (action == ACTION_MANUAL_HOLD) {
    // sub-class is wanting to manually hold Packet instance, and call releasePacket() at appropriate time
  } else {   // ACTION_RETRANSMIT*
    uint8_t priority = (action >> 24) - 1;
    uint32_t _delay = action & 0xFFFFFF;

    queueRetransmit(pkt, priority, _delay);  // ZEPHCORE: overridable (forwarder role)
  }
}

// ZEPHCORE: upstream's inline queueOutbound() from processRecvPacket().
void Dispatcher::queueRetransmit(Packet* pkt, uint8_t priority, uint32_t delay_millis) {
  pkt->_zc_own = false;
  stampQueued(pkt, delay_millis);  // ZEPHCORE: LBT logging, per-hop delay
  _mgr->queueOutbound(pkt, priority, futureMillis(delay_millis));
  if (delay_millis > 0) notifyNextDue();  // ZEPHCORE: wake for the deferred TX
}

// ZEPHCORE: duty-cycle budget gate. Defers while the remaining budget is under
// half an MTU's airtime (as upstream) and schedules the wake for when it will be
// enough. Exempt: a due admin packet (REQ/RESPONSE/ANON_REQ/CONTROL) of this node
// itself, never a relayed one; only_idx is then the one queue entry that may go
// (-1 = any). LLD 02 section 37.
bool Dispatcher::txBudgetAllowsSend(uint32_t now, int& only_idx) {
  only_idx = -1;
  uint8_t duty_pct = getDutyCyclePercent();
  if (duty_pct == 0) return true;

  uint32_t est_airtime = _radio->getEstAirtimeFor(MAX_TRANS_UNIT);
  uint32_t threshold = est_airtime / MIN_TX_BUDGET_AIRTIME_DIV;
  if (tx_budget_ms >= threshold) return true;

  int total = _mgr->getOutboundTotal();
  for (int i = 0; i < total; i++) {
    Packet* pkt = _mgr->getOutboundByIdx(i);
    if (pkt->_zc_own && isAdminPacket(pkt) && (int32_t)(_mgr->getOutboundSchedule(i) - now) <= 0
        && (only_idx < 0 || _mgr->getOutboundPriority(i) < _mgr->getOutboundPriority(only_idx))) {
      only_idx = i;
    }
  }
  if (only_idx >= 0) return true;

  uint32_t needed = threshold - tx_budget_ms;
  uint32_t delay_ms = (needed * 100U + (uint32_t)duty_pct - 1U) / (uint32_t)duty_pct;
  notifyTxQueued(delay_ms + 1U);
  return false;
}

// ZEPHCORE: the driver's LBT refused the transmit (a TRUE reading of a busy
// channel: re-queue, never force). Warn every getCADFailMaxDuration(); after
// getTxStarvationDuration() of nothing but refusals the detector is judged too
// sensitive and relaxed one step, regardless of cad.auto (persisted via
// onCadOffsetChanged()). Any successful transmit ends the streak.
void Dispatcher::onLbtRefused(uint32_t now, int len, uint32_t rx_seq) {
  noteBusyAt(now);  // ZEPHCORE: frozen backoff
  uint32_t retry = getCADFailRetryDelay();
  LOG_INF("checkSend: startSendRaw refused (LBT busy), re-queuing delay=%u", retry);
  noteTxAttempt(outbound, NULL, retry);  // before the count moves: ref = refusals before this one
  if (lbt_refusals < 255) lbt_refusals++;  // ref= on the LBT lines
  if (outbound->_zc_lbt_since == 0) outbound->_zc_lbt_since = now ? now : 1;  // cad.ceiling counts from here
  holdTxUntil(now + retry);  // nothing else goes out before the retry either
  waitForRxEnd(rx_seq);        // a busy CAD is usually a packet we are about to receive

  if (lbt_busy_start == 0) {
    lbt_busy_start = now;
    lbt_next_warn = now + getCADFailMaxDuration();
  } else {
    uint32_t streak = now - lbt_busy_start;
    if (streak > lbt_streak_max) lbt_streak_max = streak;

    if ((int32_t)(now - lbt_next_warn) >= 0) {
      _err_flags |= ERR_EVENT_CAD_TIMEOUT;
      LOG_WRN("checkSend: LBT has refused TX for %ums (len=%d, noise=%d) — channel busy or CAD too sensitive",
              (unsigned)streak, len, _radio->getNoiseFloor());
      lbt_next_warn = now + getCADFailMaxDuration();
    }
    if (streak > getTxStarvationDuration()) {
      if (_radio->cadRelaxOnTxStarvation()) {
        LOG_ERR("checkSend: TX starved %ums — relaxed CAD one step", (unsigned)streak);
        noteTxAttempt(outbound, "relax", 0);
      } else {
        LOG_ERR("checkSend: TX starved %ums — CAD already at its least sensitive step, channel may be genuinely busy",
                (unsigned)streak);
        noteTxAttempt(outbound, "relax-max", 0);
      }
      lbt_busy_start = now;
      lbt_next_warn = now + getCADFailMaxDuration();
    }
  }
  logTxFail(outbound, outbound->getRawLength());
  // Due now: next_tx_time holds it, and checkSend() must keep seeing a due
  // packet to notice the reception end that reschedules the retry. Front of the
  // queue: it keeps its place ahead of equal-priority packets.
  _mgr->requeueOutbound(outbound, outbound_priority, futureMillis(0));
  outbound = NULL;
  notifyTxQueued(retry);
}

// ZEPHCORE: `get lbt.stats`. Streaks are LBT refusals with no transmit between
// them; the radio appends its per-attempt outcome counters.
int Dispatcher::formatLbtStatus(char* buf, int cap) {
  if (cap <= 0) return 0;
  uint32_t now = (uint32_t)_ms->getMillis();
  uint32_t streak = lbt_busy_start ? now - lbt_busy_start : 0;
  int n = snprintf(buf, cap, "streak:%ums max:%ums ref:%u ceil:%u",
                   (unsigned)streak, (unsigned)(streak > lbt_streak_max ? streak : lbt_streak_max),
                   (unsigned)lbt_refusals, (unsigned)lbt_forced);
  if (n < 0) return 0;
  if (n < cap) n += _radio->formatLbtCounters(buf + n, cap - n);
  return n < cap ? n : cap - 1;  // snprintf reports the untruncated length
}

void Dispatcher::resetLbtStats() {
  lbt_streak_max = 0;
  lbt_forced = 0;
  _radio->resetLbtCounters();
}

// ZEPHCORE: frozen backoff (LLD 02 §35). A busy channel stopped the count at
// now: keep that time and the reception end the count ran from. Only the first
// verdict counts: later holds inside the same reception are not the stop.
void Dispatcher::noteBusyAt(uint32_t now) {
  if (bo_busy_at != 0) return;
  uint32_t end = _radio->getLastRxEndMillis();
  bool known = end != 0 && now - end <= 2000;
  // A hold that ran from that end stopped when it was due, not when the loop
  // got round to it: a late wake must not lengthen the remainder.
  uint32_t stop = now;
  if (known && (int32_t)(next_tx_time - end) > 0 && (int32_t)(now - next_tx_time) >= 0) stop = next_tx_time;
  bo_busy_at = stop ? stop : 1;
  bo_count_start = known ? end : 0;
}

// The part of the count still to run once the channel is idle again: from where
// the reception that ended last began (or the count's start, if it began
// earlier) to where the count was stopped, in whole slots, at least one, at
// most the window. 0 = not known (an undecoded reception, or one that began
// after the count stopped): the caller draws afresh.
uint32_t Dispatcher::frozenRetry() {
  uint32_t start = _radio->getLastRxStartMillis();
  if (start == 0 || bo_count_start == 0) return 0;
  if ((int32_t)(start - bo_busy_at) > 0) return 0;
  uint32_t from = (int32_t)(start - bo_count_start) > 0 ? start : bo_count_start;
  uint32_t left = (int32_t)(bo_busy_at - from) > 0 ? bo_busy_at - from : 0;
  uint32_t cap = getLbtWindowMs();
  if (cap != 0 && left > cap) left = cap;
  uint32_t slot = _radio->getLbtSlotMs();
  if (slot == 0) slot = LBT_BACKOFF_SLOT_FALLBACK_MS;
  left = (left + slot - 1) / slot * slot;
  return left ? left : slot;
}

// ZEPHCORE: see Dispatcher.h.
uint32_t Dispatcher::msSinceRxEnd(uint32_t now) const {
  uint32_t end = _radio->getLastRxEndMillis();
  uint32_t lag = now - end;
  return (end == 0 || lag > 2000) ? 0 : lag;
}

// ZEPHCORE: first-queue stamp for the LBT lines' q=/d= (Packet::_zc_queued_ms),
// and the cad.ceiling clock cleared (Packet::_zc_lbt_since). Only the two
// first-queue sites call it; LBT and budget re-queues keep both.
void Dispatcher::stampQueued(Packet* pkt, uint32_t delay_ms) {
  pkt->_zc_lbt_since = 0;
  pkt->_zc_tx_retried = false;
#ifdef CONFIG_ZEPHCORE_LBT_LOGGING
  pkt->_zc_queued_ms = (uint32_t)_ms->getMillis();
  pkt->_zc_queue_delay_ms = delay_ms;
#else
  (void)pkt; (void)delay_ms;
#endif
}

// ZEPHCORE: LBT diagnostic line; NULL outcome = the radio's account of its last
// startSendRaw(). Nothing at all unless CONFIG_ZEPHCORE_LBT_LOGGING.
void Dispatcher::noteTxAttempt(const Packet* pkt, const char* outcome, uint32_t retry_ms) {
#ifdef CONFIG_ZEPHCORE_LBT_LOGGING
  char buf[96];
  if (outcome == NULL) {
    if (_radio->formatLastTxAttempt(buf, sizeof(buf)) <= 0) {
      buf[0] = '?';
      buf[1] = 0;
    }
    outcome = buf;
  }
  logTxAttempt(pkt, outcome, retry_ms);
#else
  (void)pkt; (void)outcome; (void)retry_ms;
#endif
}

// ZEPHCORE: the role keeps one wake, so it is always asked for the packet due
// first: a wake for the one queued last would leave an earlier one waiting.
void Dispatcher::notifyNextDue() {
  uint32_t now = (uint32_t)_ms->getMillis();
  int total = _mgr->getOutboundTotal();
  int32_t next = INT32_MAX;
  for (int i = 0; i < total; i++) {
    int32_t wait = (int32_t)(_mgr->getOutboundSchedule(i) - now);
    if (wait < next) next = wait;
  }
  if (total > 0) notifyTxQueued(next > 0 ? (uint32_t)next : 0);
}

void Dispatcher::checkSend() {
  uint32_t now = (uint32_t)_ms->getMillis();
  // ZEPHCORE: a hold ends when its time is reached, on any pass, so the stamp
  // never ages into the wrong half of the 32-bit clock (LLD 02 §22).
  if (tx_hold && (int32_t)(next_tx_time - now) <= 0) tx_hold = false;

  if (_mgr->getOutboundCount(now) == 0) {
    cad_busy_start = 0;
    // ZEPHCORE: only a genuinely EMPTY queue ends an LBT streak — a refusal
    // re-queues a backoff ahead, so "nothing due now" is not "nothing pending".
    if (_mgr->getOutboundTotal() == 0) {
      lbt_busy_start = 0;
      lbt_refusals = 0;
      wait_rx_end = false;
      bo_busy_at = 0;
    } else {
      notifyNextDue();  // ZEPHCORE: whatever woke us used up the one pending wake
    }
    return;
  }

  updateTxBudget();

  int only_idx;
  if (!txBudgetAllowsSend(now, only_idx)) return;  // ZEPHCORE: percentage budget, own admin packets exempt

  // ZEPHCORE: a deferral waits for the reception it deferred to, then retries a
  // random number of LBT slots after its end, not on a timer drawn before it
  // (docs/lld/02-core-mesh.md §19). A completed reception also proves the
  // radio is not stuck, so the 4 s recovery count starts over.
  uint32_t rx_seq = _radio->getRxEndSeq();
  if (wait_rx_end && rx_seq != rx_end_seq_seen) {
    wait_rx_end = false;
    cad_busy_start = 0;
    // Frozen backoff: resume the count the busy channel stopped, else a fresh
    // draw (LLD 02 §35). fz= on the LBT line: 'y' resumed, 'n' drawn, '-' nothing frozen.
    char fz = '-';
    uint32_t retry = 0;
    if (bo_busy_at != 0) {
      retry = frozenRetry();
      fz = retry ? 'y' : 'n';
    }
    bo_busy_at = 0;
    if (retry == 0) retry = getCADFailRetryDelay();
    // From the reception's actual end: the mesh thread may have spent tens of
    // ms processing that packet first. A stale or missing stamp means now.
    uint32_t lag = msSinceRxEnd(now);
    holdTxUntil(now - lag + retry);
#ifdef CONFIG_ZEPHCORE_LBT_LOGGING
    char what[32];
    snprintf(what, sizeof(what), "rx-end lag=%u fz=%c", (unsigned)lag, fz);
    noteTxAttempt(NULL, what, retry);
#else
    (void)fz;
    noteTxAttempt(NULL, "rx-end", retry);
#endif
  }

  // ZEPHCORE: a busy deferral holds every transmit until next_tx_time, even once
  // the channel clears (as upstream): otherwise every node that waited out the
  // same packet sends at the instant it ends. Reached exactly = may send.
  if (tx_hold && (int32_t)(next_tx_time - now) > 0) {
    notifyTxQueued(next_tx_time - now + 1);
    return;
  }
  tx_hold = false;

  // ZEPHCORE: another radio on this node is mid-reception (forwarder role).
  if (holdTxForOtherRadio(now)) {
    uint32_t retry = getCADFailRetryDelay();
    holdTxUntil(futureMillis(retry));
    noteTxAttempt(NULL, "hold-peer", retry);
    notifyTxQueued(retry + 1);
    return;
  }

  // ZEPHCORE: also defer while the radio is not command-ready.
  bool is_receiving = _radio->isReceiving();
  bool is_radio_ready = _radio->isRadioReady();
  if (is_receiving || !is_radio_ready) {
    if (cad_busy_start == 0) {
      cad_busy_start = now;   // record when CAD busy state started
    }

    if (now - cad_busy_start > getRxStuckDuration()) {  // ZEPHCORE: upstream getCADFailMaxDuration()
      _err_flags |= ERR_EVENT_CAD_TIMEOUT;

      LOG_ERR("checkSend: CAD timeout exceeded (isReceiving=%d, isRadioReady=%d, inRecvMode=%d, rssi=%.1f, snr=%.1f, noise=%d, rx_ok=%u, rx_err=%u)",
              (int)is_receiving, (int)is_radio_ready, (int)_radio->isInRecvMode(),
              (double)_radio->getLastRSSI(), (double)_radio->getLastSNR(), _radio->getNoiseFloor(),
              (unsigned)_radio->getPacketsRecv(), (unsigned)_radio->getPacketsRecvErrors());
      // channel activity has gone on too long... (Radio might be in a bad state)
      // force the pending transmit below...
      _radio->recoverRxState();  // ZEPHCORE: walk the chip REST -> fresh RX first
      noteTxAttempt(NULL, "recover", 0);
    } else {
      noteBusyAt(now);  // ZEPHCORE: frozen backoff
      uint32_t retry = getCADFailRetryDelay();  // fallback if no reception ends
      holdTxUntil(futureMillis(retry));
      waitForRxEnd(rx_seq);
      noteTxAttempt(NULL, is_receiving ? "hold-rx" : "hold-ready", retry);
      notifyTxQueued(retry + 1);  // ZEPHCORE: schedule the wake
      return;
    }
  }
  cad_busy_start = 0;  // reset busy state

  // ZEPHCORE: the priority is kept for a re-queue; over budget only the exempt packet goes.
  if (only_idx >= 0) {
    outbound_priority = _mgr->getOutboundPriority(only_idx);
    outbound = _mgr->removeOutboundByIdx(only_idx);
  } else {
    outbound_priority = _mgr->peekNextOutboundPriority(now);
    outbound = _mgr->getNextOutbound(now);
  }
  if (outbound) {
    int len = 0;
    uint8_t raw[MAX_TRANS_UNIT];

    raw[len++] = outbound->header;
    if (outbound->hasTransportCodes()) {
      memcpy(&raw[len], &outbound->transport_codes[0], 2); len += 2;
      memcpy(&raw[len], &outbound->transport_codes[1], 2); len += 2;
    }
    raw[len++] = outbound->path_len;
    len += Packet::writePath(&raw[len], outbound->path, outbound->path_len);

    if (len + outbound->payload_len > MAX_TRANS_UNIT) {
      MESH_DEBUG_PRINTLN("%s Dispatcher::checkSend(): FATAL: Invalid packet queued... too long, len=%d", getLogDateTime(), len + outbound->payload_len);
      _mgr->free(outbound);
      outbound = NULL;
    } else {
      memcpy(&raw[len], outbound->payload, outbound->payload_len); len += outbound->payload_len;

      uint32_t max_airtime = _radio->getEstAirtimeFor(len)*3/2;
      if (max_airtime < 300) max_airtime = 300;  // ZEPHCORE: IRQ/work-queue latency must not clip short packets
      outbound_start = now;

      // ZEPHCORE: final gate, closing the gap since the checks above. Also
      // covers a radio that published its completion but is still re-arming RX.
      if (_radio->isReceiving() || !_radio->isRadioReady() || _radio->isTxActive()) {
        noteBusyAt(now);  // ZEPHCORE: frozen backoff
        uint32_t retry = getCADFailRetryDelay();
        noteTxAttempt(outbound, "final", retry);
        if (outbound->_zc_lbt_since == 0) outbound->_zc_lbt_since = now ? now : 1;
        _mgr->requeueOutbound(outbound, outbound_priority, futureMillis(0));  // held by next_tx_time
        outbound = NULL;
        holdTxUntil(now + retry);
        waitForRxEnd(rx_seq);
        notifyTxQueued(retry);
        return;
      }

      // ZEPHCORE: cad.ceiling. Deferred that long since its first refusal: send
      // without LBT CAD; a reception in progress still holds it (LLD 02 §27).
      uint32_t ceiling = getLbtCeilingMs();
      bool forced = ceiling != 0 && outbound->_zc_lbt_since != 0 &&
                    now - outbound->_zc_lbt_since >= ceiling;
      bool success = forced ? _radio->startSendRawNoLbt(raw, len) : _radio->startSendRaw(raw, len);
      if (!success) {
        onLbtRefused(now, len, rx_seq);  // ZEPHCORE: re-queue (upstream drops the packet)
        return;
      }
      noteTxAttempt(outbound, forced ? "ceiling" : NULL, 0);
      outbound_expiry = futureMillis(max_airtime);
      cad_busy_start = 0;  // ZEPHCORE: a transmit got out
      wait_rx_end = false;
      bo_busy_at = 0;
      if (forced) {
        // Not a clear channel: the LBT streak (and its starvation relax) goes on.
        if (lbt_forced < UINT32_MAX) lbt_forced++;
        LOG_WRN("checkSend: cad.ceiling — sent without LBT after %ums deferred (len=%d)",
                (unsigned)(now - outbound->_zc_lbt_since), len);
      } else {
        if (lbt_busy_start != 0 && now - lbt_busy_start > lbt_streak_max) {
          lbt_streak_max = now - lbt_busy_start;
        }
        lbt_busy_start = 0;
        lbt_refusals = 0;
      }
    }
  }
}

Packet* Dispatcher::obtainNewPacket() {
  auto pkt = _mgr->allocNew();  // TODO: zero out all fields
  if (pkt == NULL) {
    _err_flags |= ERR_EVENT_FULL;
  } else {
    pkt->payload_len = pkt->path_len = 0;
    pkt->_snr = 0;
  }
  return pkt;
}

void Dispatcher::releasePacket(Packet* packet) {
  _mgr->free(packet);
}

void Dispatcher::sendPacket(Packet* packet, uint8_t priority, uint32_t delay_millis) {
  if (!Packet::isValidPathLen(packet->path_len) || packet->payload_len > MAX_PACKET_PAYLOAD) {
    MESH_DEBUG_PRINTLN("%s Dispatcher::sendPacket(): ERROR: invalid packet... path_len=%d, payload_len=%d", getLogDateTime(), (uint32_t) packet->path_len, (uint32_t) packet->payload_len);
    _mgr->free(packet);
  } else {
    packet->_zc_own = true;  // ZEPHCORE
    stampQueued(packet, delay_millis);  // ZEPHCORE: LBT logging, per-hop delay
    _mgr->queueOutbound(packet, priority, futureMillis(delay_millis));
    // ZEPHCORE: wake the loop even for delay 0. Every sender runs on the mesh
    // thread, but some from an event that does not run loop() (a UI button
    // advert); the drain event is what sends the packet then.
    notifyNextDue();
  }
}

// Utility function -- handles the case where millis() wraps around back to zero
//   2's complement arithmetic will handle any unsigned subtraction up to HALF the word size (32-bits in this case)
bool Dispatcher::millisHasNowPassed(uint32_t timestamp) const {
  return (int32_t)((uint32_t)_ms->getMillis() - timestamp) > 0;
}

uint32_t Dispatcher::futureMillis(int millis_from_now) const {
  return (uint32_t)_ms->getMillis() + millis_from_now;
}

}
