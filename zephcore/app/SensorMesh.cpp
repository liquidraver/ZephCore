#include "SensorMesh.h"
#include <helpers/RoutingPolicy.h>
#include <helpers/sensors/LPPDataHelpers.h>
#include <helpers/UTF8Helpers.h>

// ZEPHCORE: platform includes and helpers.
#include <mesh/Utils.h>
#include <Serial.h>
#include <helpers/PacketLog.h>
#include <adapters/radio/LoRaRadio.h>
#include <adapters/sensors/ZephyrSensorManager.h>
#include <adapters/gps/ZephyrGPSManager.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

LOG_MODULE_REGISTER(zephcore_sensor, CONFIG_ZEPHCORE_MAIN_LOG_LEVEL);

static inline mesh::LoRaRadio& getRadioDriver(mesh::Radio* radio) {
  return *static_cast<mesh::LoRaRadio*>(radio);
}

// ZEPHCORE: upstream's variant-global rtc_clock is the mesh's own clock here.
#define rtc_clock (*getRTCClock())

/* ------------------------------ Config -------------------------------- */

#ifndef LORA_FREQ
  #define LORA_FREQ   915.0
#endif
#ifndef LORA_BW
  #define LORA_BW     250
#endif
#ifndef LORA_SF
  #define LORA_SF     10
#endif
#ifndef LORA_CR
  #define LORA_CR      5
#endif
#ifndef LORA_TX_POWER
  #define LORA_TX_POWER  20
#endif

#ifndef ADVERT_NAME
  #define  ADVERT_NAME   "sensor"
#endif
#ifndef ADVERT_LAT
  #define  ADVERT_LAT  0.0
#endif
#ifndef ADVERT_LON
  #define  ADVERT_LON  0.0
#endif

#ifndef ADMIN_PASSWORD
  #define  ADMIN_PASSWORD  "password"
#endif

#ifndef SERVER_RESPONSE_DELAY
  #define SERVER_RESPONSE_DELAY   0  // ZEPHCORE: upstream 300 (LLD 02)
#endif

#ifndef TXT_ACK_DELAY
  #define TXT_ACK_DELAY     0  // ZEPHCORE: upstream 200; channel access is checkSend()'s (LLD 02)
#endif

#ifndef SENSOR_READ_INTERVAL_SECS
  #define SENSOR_READ_INTERVAL_SECS  60
#endif

/* ------------------------------ Code -------------------------------- */

#define FIRMWARE_VER_LEVEL       1

#define REQ_TYPE_LOGIN               0x00
#define REQ_TYPE_GET_STATUS          0x01
#define REQ_TYPE_KEEP_ALIVE          0x02
#define REQ_TYPE_GET_TELEMETRY_DATA  0x03
#define REQ_TYPE_GET_AVG_MIN_MAX     0x04
#define REQ_TYPE_GET_ACCESS_LIST     0x05
#define REQ_TYPE_GET_NEIGHBOURS      0x06  // repeater only (at present)

#define REQ_TYPE_SUBSCRIBE           0x08
#define REQ_TYPE_UNSUBSCRIBE         0x09

#define RESP_SERVER_LOGIN_OK      0   // response to ANON_REQ

#define CLI_REPLY_DELAY_MILLIS  0  // ZEPHCORE: upstream 1000 (LLD 02)

#define LAZY_CONTACTS_WRITE_DELAY       5000

#define ALERT_ACK_EXPIRY_MILLIS         8000   // wait 8 secs for ACKs to alert messages

// ZEPHCORE: as the repeater and room server.
#define REPLAY_BOOT_SLACK               10    // seconds below the boot clock where replay marks start

// ZEPHCORE: no openAppend() here: no log file on flash

/* --------------------- Cayenne LPP helpers ----------------------------*/

static const uint8_t* findTelemValueRaw(const uint8_t* buf, uint8_t size, uint8_t channel, uint8_t type) {
  uint8_t i = 0;

  while (i + 2 < size) {
    uint8_t ch = buf[i++];  // Get channel #
    uint8_t t = buf[i++];  // Get data type
    uint8_t sz = LPPData::getDataSize(t);

    if (ch == channel && t == type) return &buf[i];
    i += sz;  // skip
  }
  return NULL;   // not found
}

static uint8_t copyTelemWithoutGPS(uint8_t* dest, const uint8_t* buf, uint8_t size) {
  uint8_t i = 0, n = 0;

  while (i + 2 < size) {
    uint8_t sz = 2 + LPPData::getDataSize(buf[i + 1]);   // channel, type, data
    if (i + sz > size) break;   // truncated record
    if (buf[i + 1] != LPP_GPS) {
      memcpy(&dest[n], &buf[i], sz);
      n += sz;
    }
    i += sz;
  }
  return n;
}

static bool hasGPSDelta(const uint8_t* deltas, uint8_t len) {
  for (uint8_t i = 0; i + 2 < len; i += 2 + LPPData::getDataSize(deltas[i + 1])) {
    if (deltas[i + 1] == LPP_GPS) return true;
  }
  return false;
}

static float findTelemValue(const uint8_t* buf, uint8_t size, uint8_t channel, uint8_t type, float def_value) {
  uint8_t i = 0;

  while (i + 2 < size) {
    uint8_t ch = buf[i++];  // Get channel #
    uint8_t t = buf[i++];  // Get data type
    uint8_t sz = LPPData::getDataSize(t);

    if (ch == channel && t == type) {
      return LPPData::getFloat(&buf[i], sz, LPPData::getMultiplier(t), LPPData::isSigned(t));
    }
    i += sz;  // skip
  }
  return def_value;   // not found
}

/* ------------------ end Cayenne LPP helpers ----------------------*/

#include <helpers/GPSLocHelper.h>

bool SensorMesh::telemHasChanged(ClientInfo* c) {
  auto buf = telemetry.getBuffer();
  uint8_t size = telemetry.getSize();
  uint8_t i = 0;
  bool changed = false;

  while (i + 2 < c->extra.sensor.min_deltas_len) {
    uint8_t ch = c->extra.sensor.min_deltas[i];    // Get channel #
    uint8_t t = c->extra.sensor.min_deltas[i + 1];     // Get data type
    uint8_t sz = LPPData::getDataSize(t);

    if (t == LPP_GPS) {  // special case for movement detection
      // NOTE: actual min_delta is NOT LPP_GPS but should be a LPP_DISTANCE value (4 byte, unsigned)
      float min_distance = LPPData::getFloat(&c->extra.sensor.min_deltas[i + 2], LPPData::getDataSize(LPP_DISTANCE), LPPData::getMultiplier(LPP_DISTANCE), false);
      float prev_lat, prev_lon, _alt;
      LPPData::readGPS(&c->extra.sensor.prev_telem[i + 2], prev_lat, prev_lon, _alt);
      float curr_lat, curr_lon;
      {
        const uint8_t* curr = findTelemValueRaw(buf, size, ch, t);
        if (curr) {
          LPPData::readGPS(curr, curr_lat, curr_lon, _alt);
        } else {
          curr_lat = curr_lon = 0.0f;
        }
      }
      float dist = GPSLocHelper::calcGreatArcMeters(prev_lat, prev_lon, curr_lat, curr_lon);
      if (dist > min_distance) changed = true;   // Yes, has Moved!
    } else {
      float min_delta = LPPData::getFloat(&c->extra.sensor.min_deltas[i + 2], sz, LPPData::getMultiplier(t), LPPData::isSigned(t));
      float pv = LPPData::getFloat(&c->extra.sensor.prev_telem[i + 2], sz, LPPData::getMultiplier(t), LPPData::isSigned(t));

      float v = findTelemValue(buf, size, ch, t, 0.0f);
      if (fabsf(v - pv) > min_delta) changed = true;   // Yes, has changed  // ZEPHCORE: fabsf, Arduino's abs() is a macro
    }

    i += 2 + sz;  // skip
  }
  if (changed) {
    // take snapshot of all _monitored_ telem values, for next cycle
    i = 0;
    while (i + 2 < c->extra.sensor.min_deltas_len) {
      uint8_t ch = c->extra.sensor.min_deltas[i];    // Get channel #
      uint8_t t = c->extra.sensor.min_deltas[i + 1];     // Get data type
      uint8_t sz = LPPData::getDataSize(t);

      c->extra.sensor.prev_telem[i] = ch;
      c->extra.sensor.prev_telem[i + 1] = t;
      if (t == LPP_GPS) {  // special case for GPS data
        const uint8_t* v_ptr = findTelemValueRaw(buf, size, ch, t);
        if (v_ptr) {
          memcpy(&c->extra.sensor.prev_telem[i + 2], v_ptr, 9);  // LPP_GPS format: 3 x 3 byte values
        } else {
          memset(&c->extra.sensor.prev_telem[i + 2], 0, 9);
        }
      } else {
        float v = findTelemValue(buf, size, ch, t, 0.0f);
        LPPData::putFloat(&c->extra.sensor.prev_telem[i + 2], v, sz, LPPData::getMultiplier(t), LPPData::isSigned(t));
      }
      i += 2 + sz;  // skip
    }
  }
  return changed;
}

// ZEPHCORE: the reply is cut to max_len (maxReplyLen()), where upstream loses a longer one.
uint8_t SensorMesh::handleRequest(ClientInfo* from, uint32_t sender_timestamp, uint8_t req_type, uint8_t* payload, size_t payload_len, size_t max_len) {
  uint8_t perms = from->isAdmin() ? 0xFF : from->permissions;

  memcpy(reply_data, &sender_timestamp, 4);   // reflect sender_timestamp back in response packet (kind of like a 'tag')

  if (req_type == REQ_TYPE_GET_TELEMETRY_DATA) {  // allow all
    uint8_t perm_mask = ~(payload[0]);    // NEW: first reserved byte (of 4), is now inverse mask to apply to permissions

    telemetry.reset(max_len - 4);  // ZEPHCORE: max_len
    telemetry.addVoltage(TELEM_CHANNEL_SELF, (float)_board.getBattMilliVolts() / 1000.0f);  // ZEPHCORE: _board
    // query other sensors -- target specific
    if ((perms & PERM_ACL_ROLE_MASK) == PERM_ACL_GUEST) {
      perm_mask = 0x00;  // just base telemetry allowed
    } else if (from->shared_login) {
      perm_mask &= ~TELEM_PERM_LOCATION;   // shared read-only password, no location
    }
    sensors.querySensors(perm_mask, telemetry);
    // TODO: let requester know permissions they have:  telemetry.addPresence(TELEM_CHANNEL_SELF, perms);
    float temperature = _board.getMCUTemperature();  // ZEPHCORE: _board
    if (!isnan(temperature)) {   // Supported boards with built-in temperature sensor. ESP32-C3 may return NAN
      telemetry.addTemperature(TELEM_CHANNEL_SELF, temperature);    // Built-in MCU Temperature
    }
    // ZEPHCORE: wake the GPS for a fresher fix, as the repeater; gated like the position.
    if ((perm_mask & TELEM_PERM_LOCATION) && gps_is_enabled()) {
      gps_request_fresh_fix();
    }

    uint8_t tlen = telemetry.getSize();
    memcpy(&reply_data[4], telemetry.getBuffer(), tlen);
    return 4 + tlen;  // reply_len
  }
  if (req_type == REQ_TYPE_GET_AVG_MIN_MAX && (perms & PERM_ACL_ROLE_MASK) >= PERM_ACL_READ_ONLY) {
    uint32_t start_secs_ago, end_secs_ago;
    memcpy(&start_secs_ago, &payload[0], 4);
    memcpy(&end_secs_ago, &payload[4], 4);
    uint8_t res1 = payload[8];   // reserved for future  (extra query params)
    uint8_t res2 = payload[9];

    MinMaxAvg data[8];
    int n;
    if (res1 == 0 && res2 == 0) {
      n = querySeriesData(start_secs_ago, end_secs_ago, data, 8);
    } else {
      n = 0;
    }

    uint8_t ofs = 4;
    {
      uint32_t now = getRTCClock()->getCurrentTime();
      memcpy(&reply_data[ofs], &now, 4); ofs += 4;
    }

    for (int i = 0; i < n; i++) {
      auto d = &data[i];
      if (isnan(d->_avg)) continue;  // ZEPHCORE: no reading in the window: left out, not NaN cast to an integer
      reply_data[ofs++] = d->_channel;
      reply_data[ofs++] = d->_lpp_type;
      uint8_t sz = LPPData::getDataSize(d->_lpp_type);
      uint32_t mult = LPPData::getMultiplier(d->_lpp_type);
      bool is_signed = LPPData::isSigned(d->_lpp_type);
      ofs += LPPData::putFloat(&reply_data[ofs], d->_min, sz, mult, is_signed);
      ofs += LPPData::putFloat(&reply_data[ofs], d->_max, sz, mult, is_signed);
      ofs += LPPData::putFloat(&reply_data[ofs], d->_avg, sz, mult, is_signed);
    }
    return ofs;
  }
  if (req_type == REQ_TYPE_GET_ACCESS_LIST && (perms & PERM_ACL_ROLE_MASK) == PERM_ACL_ADMIN) {
    uint8_t res1 = payload[0];   // reserved for future  (extra query params)
    uint8_t res2 = payload[1];
    if (res1 == 0 && res2 == 0) {
      uint8_t ofs = 4;
      for (int i = 0; i < acl.getNumClients() && (size_t)(ofs + 7) <= max_len; i++) {  // ZEPHCORE: max_len
        auto c = acl.getClientByIdx(i);
        if (c->permissions == 0) continue;  // skip deleted entries
        memcpy(&reply_data[ofs], c->id.pub_key, 6); ofs += 6;  // just 6-byte pub_key prefix
        reply_data[ofs++] = c->permissions;
      }
      return ofs;
    }
  }
  if (req_type == REQ_TYPE_SUBSCRIBE && payload_len >= 8 && (perms & PERM_ACL_ROLE_MASK) >= PERM_ACL_READ_ONLY) {
    uint16_t timeout_secs;
    memcpy(&timeout_secs, &payload[4], 2);
    uint8_t  reserved = payload[6];
    uint8_t  min_deltas_len = payload[7];
    (void)reserved;  // ZEPHCORE: -Wunused
    RegionEntry* r;
    if (recv_pkt_region && !recv_pkt_region->isWildcard()) {   // use request scope
      r = recv_pkt_region;
    } else {   // use default scope
      r = region_map.getDefaultRegion();
    }
    uint8_t reply_len;
    if (r && min_deltas_len >= 3 && min_deltas_len <= sizeof(from->extra.sensor.min_deltas)
        && payload_len >= 8 + (size_t)min_deltas_len   // ZEPHCORE: records whole, and prev_telem holds each
        && LPPData::recordsFit(&payload[8], min_deltas_len, sizeof(from->extra.sensor.prev_telem))
        && !(from->shared_login && hasGPSDelta(&payload[8], min_deltas_len))) {   // no movement alerts without location access
      memcpy(&from->extra.sensor.push_tag, &payload[0], 4);
      from->extra.sensor.scope_region_id = r->id;
      from->extra.sensor.expiry_timestamp = getRTCClock()->getCurrentTime() + timeout_secs;
      from->extra.sensor.min_deltas_len = min_deltas_len;
      memcpy(from->extra.sensor.min_deltas, &payload[8], min_deltas_len);
      // reply with actual expiry seconds (we could modify/impose restriction)
      memcpy(&reply_data[4], &timeout_secs, 2);
      memset(&reply_data[6], 0, 2);  // reserved
      strcpy((char *)&reply_data[8], r ? r->name : "");  // reply with name of scope that will be used
      reply_len = 8 + strlen((char *)&reply_data[8]);
    } else {
      memset(&reply_data[4], 0, 4);  // expiry secs (0 for error)
      reply_len = 8;
    }
    return reply_len;
  }
  if (req_type == REQ_TYPE_UNSUBSCRIBE && (perms & PERM_ACL_ROLE_MASK) >= PERM_ACL_READ_ONLY) {
    from->extra.sensor.scope_region_id = 0;
    from->extra.sensor.push_tag = 0;
    from->extra.sensor.expiry_timestamp = 0;
    from->extra.sensor.min_deltas_len = 0;
    // REVISIT: maybe return some stats, eg total number of telemetry pushes since SUBSCRIBE?
    memset(&reply_data[4], 0, 8);  // success
    getRNG()->random(&reply_data[12], 2);   // just some entropy for better packet-hash uniqueness
    return 12 + 2;
  }
  return 0;  // unknown command
}

mesh::Packet* SensorMesh::createSelfAdvert() {
  uint8_t app_data[MAX_ADVERT_DATA_SIZE];
  uint8_t app_data_len = _cli.buildAdvertData(ADV_TYPE_SENSOR, app_data);

  return createAdvert(self_id, app_data, app_data_len);
}

void SensorMesh::sendAlert(const ClientInfo* c, Trigger* t) {
  int text_len = strlen(t->text);

  uint8_t data[MAX_PACKET_PAYLOAD];
  memcpy(data, &t->timestamp, 4);
  data[4] = (TXT_TYPE_PLAIN << 2) | t->attempt;  // attempt and flags
  memcpy(&data[5], t->text, text_len);

  // calc expected ACK reply
  mesh::Utils::sha256((uint8_t *)&t->expected_acks[t->attempt], 4, data, 5 + text_len, self_id.pub_key, PUB_KEY_SIZE);
  t->attempt++;

  auto pkt = createDatagram(PAYLOAD_TYPE_TXT_MSG, c->id, c->shared_secret, data, 5 + text_len);
  if (pkt) {
    if (c->out_path_len != OUT_PATH_UNKNOWN) {  // we have an out_path, so send DIRECT
      sendDirect(pkt, c->out_path, c->out_path_len);
    } else {
      unsigned long delay_millis = 0;
      sendFloodScoped(default_scope, pkt, delay_millis, _prefs.path_hash_mode + 1);
    }
  }
  t->send_expiry = futureMillis(ALERT_ACK_EXPIRY_MILLIS);
}

void SensorMesh::alertIf(bool condition, Trigger& t, AlertPriority pri, const char* text) {
  if (condition) {
    if (!t.isTriggered() && num_alert_tasks < MAX_CONCURRENT_ALERTS) {
      StrHelper::strncpy(t.text, text, sizeof(t.text));
      t.pri = pri;
      t.send_expiry = 0;  // signal that initial send is needed
      t.attempt = 4;
      t.curr_contact_idx = -1;  // start iterating thru contacts[]

      alert_tasks[num_alert_tasks++] = &t;  // add to queue
    }
  } else {
    if (t.isTriggered()) {
      t.text[0] = 0;
      // remove 't' from alert queue
      int i = 0;
      while (i < num_alert_tasks && alert_tasks[i] != &t) i++;

      if (i < num_alert_tasks) {  // found,  now delete from array
        num_alert_tasks--;
        while (i < num_alert_tasks) {
          alert_tasks[i] = alert_tasks[i + 1];
          i++;
        }
      }
    }
  }
}

// ZEPHCORE: no getAirtimeBudgetFactor(): our Dispatcher takes getDutyCyclePercent() (SensorMesh.h).

// ZEPHCORE: ours. The sensor never forwards; `set repeat on` is refused (handleCommand).
bool SensorMesh::allowPacketForward(const mesh::Packet* packet) {
  (void)packet;
  return false;
}

// ZEPHCORE: no calcRxDelay() here: rx delay is replaced by the adaptive contention window

// ZEPHCORE: ours. Flood and direct forwards: one LBT slot draw (LLD 02 §21).
uint32_t SensorMesh::getRetransmitDelay(const mesh::Packet* packet) {
  (void)packet;
  return computeForwardDelay();
}
uint32_t SensorMesh::getDirectRetransmitDelay(const mesh::Packet* packet) {
  (void)packet;
  return computeForwardDelay();
}
int SensorMesh::getInterferenceThreshold() const {
  return _prefs.interference_threshold;
}
// ZEPHCORE: no getCADEnabled() or getAGCResetInterval(): CAD and AGC belong to the radio adapter.

void SensorMesh::startRegionsLoad() {
  temp_map.resetFrom(region_map);   // rebuild regions in a temp instance
  memset(load_stack, 0, sizeof(load_stack));
  load_stack[0] = &temp_map.getWildcard();
  region_load_active = true;
}

// ZEPHCORE: ours. Through RepeaterDataStore.
bool SensorMesh::saveRegions() {
  return region_map.save(_store->getFS());
}

void SensorMesh::onDefaultRegionChanged(const RegionEntry* r) {
  if (r) {
    region_map.getTransportKeysFor(*r, &default_scope, 1);
  } else {
    memset(default_scope.key, 0, sizeof(default_scope.key));
  }
}

// ZEPHCORE: ours. The repeater's login (constant-time compare, failed-login
// limit, replay floor, request mark, admin entries flushed at once) with
// upstream's sensor rule for the alert permissions of a new admin.
uint8_t SensorMesh::handleLoginReq(const mesh::Identity& sender, const uint8_t* secret, uint32_t sender_timestamp, const uint8_t* data, bool is_flood) {
  ClientInfo* client = nullptr;
  if (data[0] == 0) {   // blank password, just check if sender is in ACL
    client = acl.getClient(sender.pub_key, PUB_KEY_SIZE);
  }

  if (client == nullptr) {
    /* No password is compared, the right one included, while the failed-login
     * limit is spent: otherwise guessing is limited by airtime only. */
    if (login_fail_limiter.blocked(getRTCClock()->getCurrentTime())) {
      LOG_WRN("Login rate-limited (failed attempts exceeded)");
      return 0;
    }

    /* Constant-time comparison of zero-padded copies, as the repeater. */
    uint8_t received[sizeof(_prefs.password)] = {0};
    uint8_t admin_pw[sizeof(_prefs.password)] = {0};
    uint8_t guest_pw[sizeof(_prefs.guest_password)] = {0};
    uint8_t ro_pw[sizeof(_prefs.ro_password)] = {0};
    memcpy(received, data, strnlen((const char *)data, sizeof(received) - 1));
    memcpy(admin_pw, _prefs.password, strnlen(_prefs.password, sizeof(admin_pw) - 1));
    memcpy(guest_pw, _prefs.guest_password, strnlen(_prefs.guest_password, sizeof(guest_pw) - 1));
    memcpy(ro_pw, _prefs.ro_password, strnlen(_prefs.ro_password, sizeof(ro_pw) - 1));
    bool admin_match = mesh::Utils::constantTimeEqual(received, admin_pw, sizeof(received));
    bool ro_match = mesh::Utils::constantTimeEqual(received, ro_pw, sizeof(received));
    bool guest_match = mesh::Utils::constantTimeEqual(received, guest_pw, sizeof(received));
    /* Empty stored passwords match nothing (guest blank = disabled, as upstream sensor). */
    if (_prefs.password[0] == 0) admin_match = false;
    if (_prefs.ro_password[0] == 0) ro_match = false;
    if (_prefs.guest_password[0] == 0) guest_match = false;

    uint8_t perms;
    if (admin_match) {
      perms = PERM_ACL_ADMIN;
    } else if (ro_match) {
      perms = PERM_ACL_READ_ONLY;
    } else if (guest_match) {
      perms = PERM_ACL_GUEST;
    } else {
      if (!login_fail_limiter.allow(getRTCClock()->getCurrentTime())) {
        LOG_WRN("Login rate-limited (failed attempts exceeded)");
      } else {
        LOG_WRN("Invalid password");
      }
      return 0;
    }

    bool shared_pw = perms != PERM_ACL_ADMIN;
    client = acl.putClient(sender, shared_pw ? 0 : PERM_RECV_ALERTS_HI | PERM_RECV_ALERTS_LO, shared_pw);  // add to contacts (if not already known)
    if (client == NULL) return 0;  // table full of admins (or of saved entries, for a shared password)
    if (client->last_timestamp < _replay_floor) client->last_timestamp = _replay_floor;  // a new entry too
    if (sender_timestamp <= client->last_timestamp) {
      LOG_WRN("Possible login replay attack!");
      return 0;
    }

    LOG_INF("Login success");
    uint8_t prev_perms = client->permissions;
    bool secret_changed = memcmp(client->shared_secret, secret, PUB_KEY_SIZE) != 0;

    client->last_timestamp = sender_timestamp;
    client->last_req_timestamp = sender_timestamp;  // a login clears a forged request mark
    bool saved = client->permissions != 0 && !client->shared_login;
    if (!shared_pw) {
      if (!saved) client->permissions |= PERM_RECV_ALERTS_HI | PERM_RECV_ALERTS_LO;  // same defaults as a new admin
      client->permissions |= PERM_ACL_ADMIN;
      client->shared_login = false;
    } else if (!saved) {  // shared passwords don't change saved entries
      client->permissions = perms;
      client->shared_login = true;
    }
    memcpy(client->shared_secret, secret, PUB_KEY_SIZE);

    if (client->isAdmin() && (client->permissions != prev_perms || secret_changed)) {
      /* Flush admin sessions now: the entry carries the session's shared
       * secret, and losing it to a power cut locks the client out. */
      acl.save(_store->getFS());
      dirty_contacts_expiry = 0;
    }
  } else if (sender_timestamp > client->last_timestamp) {
    // A fresh blank re-login of a known client clears a forged request mark; it
    // proves no password, so it never moves last_timestamp (LLD 07 section 28).
    client->last_req_timestamp = sender_timestamp;
  } else {
    // A blank re-login at or below the mark is a replay: no reply.
    LOG_WRN("Possible login replay attack!");
    return 0;
  }
  client->last_activity = getRTCClock()->getCurrentTime();

  if (is_flood) {
    client->out_path_len = OUT_PATH_UNKNOWN;  // need to rediscover out_path
  }

  uint32_t now = getRTCClock()->getCurrentTimeUnique();
  memcpy(reply_data, &now, 4);   // response packets always prefixed with timestamp
  reply_data[4] = RESP_SERVER_LOGIN_OK;
  reply_data[5] = 0;
  reply_data[6] = client->isAdmin() ? 1 : 0;
  reply_data[7] = client->permissions;
  getRNG()->random(&reply_data[8], 4);   // random blob to help packet-hash uniqueness
  reply_data[12] = FIRMWARE_VER_LEVEL;

  return 13;  // reply length
}

// ZEPHCORE: ours. Region load lines, blank lines, the reply-header budget, the
// two `setperm` formats and the replay floor (as the repeater), `set repeat on`
// refused (D2 of devdocs/SENSOR_ROLE_PLAN.md); upstream's order otherwise.
void SensorMesh::handleCommand(ClientInfo* from, uint32_t sender_timestamp, char* command, char* reply) {
  if (region_load_active) {
    handleRegionLoadLine(from, sender_timestamp, command, reply);
    return;
  }
  if (StrHelper::isBlank(command)) { reply[0] = 0; return; }

  while (*command == ' ') command++;   // skip leading spaces

  uint8_t hdr_used = 0;
  if (strlen(command) > 4 && command[2] == '|') {  // optional prefix (for companion radio CLI)
    memcpy(reply, command, 3);  // reflect the prefix back
    reply += 3;
    command += 3;
    hdr_used = 3;
  }
  _cli.setReplyHeaderUsed(hdr_used);

  // first, see if this is a custom-handled CLI command (ie. in main.cpp)
  if (handleCustomCommand(sender_timestamp, command, reply)) {
    return;   // command has been handled
  }

  // handle sensor-specific CLI commands
  if (memcmp(command, "setperm ", 8) == 0) {   // setperm {pubkey-hex} {perms-int8}, or the app's setperm {perms-hex} {pubkey-hex}
    char* first = &command[8];
    char* sp = strchr(first, ' ');
    if (sp == NULL) {
      strcpy(reply, "Err - bad params");
    } else {
      *sp++ = 0;
      char* hex;
      uint8_t perms;
      if (strlen(first) <= 2) {
        perms = (uint8_t)strtol(first, nullptr, 16);
        hex = sp;
      } else {
        hex = first;
        perms = (uint8_t)atoi(sp);
      }
      uint8_t pubkey[PUB_KEY_SIZE];
      int hex_len = strlen(hex);
      if (hex_len > PUB_KEY_SIZE * 2) hex_len = PUB_KEY_SIZE * 2;
      if (mesh::Utils::fromHex(pubkey, hex_len / 2, hex)) {
        if (acl.applyPermissions(self_id, pubkey, hex_len / 2, perms)) {
          dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);   // trigger acl.save()
          ClientInfo* c = acl.getClient(pubkey, hex_len / 2);  // a new entry starts at the floor
          if (c && c->last_timestamp < _replay_floor) c->last_timestamp = _replay_floor;
          if (c && c->last_req_timestamp < _replay_floor) c->last_req_timestamp = _replay_floor;
          strcpy(reply, "OK");
        } else {
          strcpy(reply, "Err - invalid params");
        }
      } else {
        strcpy(reply, "Err - bad pubkey");
      }
    }
  } else if (sender_timestamp == 0 && strcmp(command, "get acl") == 0) {
    Serial.println("ACL:");
    for (int i = 0; i < acl.getNumClients(); i++) {
      auto c = acl.getClientByIdx(i);
      if (c->permissions == 0) continue;  // skip deleted entries

      Serial.printf("%02X ", c->permissions);
      mesh::Utils::printHex(Serial, c->id.pub_key, PUB_KEY_SIZE);
      Serial.printf("\n");
    }
    reply[0] = 0;
  } else if (strcmp(command, "io") == 0 || memcmp(command, "io ", 3) == 0) { // io {value}: write, io: read
    if (command[2] == ' ') { // it's a write
      uint32_t val = 0;
      uint32_t g = _board.getGpio();
      bool ok;
      if (command[3] == 'r') { // reset bits
        ok = sscanf(&command[4], "%x", &val) == 1;
        val = g & ~val;
      } else if (command[3] == 's') { // set bits
        ok = sscanf(&command[4], "%x", &val) == 1;
        val |= g;
      } else if (command[3] == 't') { // toggle bits
        ok = sscanf(&command[4], "%x", &val) == 1;
        val ^= g;
      } else { // set value
        ok = sscanf(&command[3], "%x", &val) == 1;
      }
      if (!ok) {
        strcpy(reply, "Err - bad params");
        return;
      }
      _board.setGpio(val);
    }
    sprintf(reply, "%x", _board.getGpio());
  } else if (memcmp(command, "set repeat on", 13) == 0) {
    strcpy(reply, "ERR - repeat now deprecated");  // a sensor never forwards, as the room server
  } else{
    _cli.handleCommand(sender_timestamp, command, reply);  // common CLI commands
  }
}

// ZEPHCORE: ours. Also records whether the packet was an unscoped flood; a
// transport flood with code 0 is one, wildcard deny included (UPSTREAM_TRACKER 01f9293b).
mesh::DispatcherAction SensorMesh::onRecvPacket(mesh::Packet* pkt) {
  recv_pkt_unscoped_flood = mesh::isUnscopedFlood(pkt);
  if (recv_pkt_unscoped_flood) {
    if (region_map.getWildcard().flags & REGION_DENY_FLOOD) {
      recv_pkt_region = NULL;
    } else {
      recv_pkt_region = &region_map.getWildcard();
    }
  } else if (pkt->getRouteType() == ROUTE_TYPE_TRANSPORT_FLOOD) {
    recv_pkt_region = region_map.findMatch(pkt, REGION_DENY_FLOOD);
  } else {
    recv_pkt_region = NULL;
  }
  return Mesh::onRecvPacket(pkt);
}

void SensorMesh::onAnonDataRecv(mesh::Packet* packet, const uint8_t* secret, const mesh::Identity& sender, uint8_t* data, size_t len) {
  if (packet->getPayloadType() == PAYLOAD_TYPE_ANON_REQ) {  // received an initial request by a possible admin client (unknown at this stage)
    uint32_t timestamp;
    memcpy(&timestamp, data, 4);

    data[len] = 0;  // ensure null terminator
    uint8_t reply_len;
    if (data[4] == 0 || data[4] >= ' ') {   // is password, ie. a login request
      // ZEPHCORE: a password is text, then zero padding; anything else is dropped
      // before it can move the client's timestamp (LLD 07 section 28).
      if (!StrHelper::isTextThenPadding(&data[4], len - 4)) return;
      reply_len = handleLoginReq(sender, secret, timestamp, &data[4], packet->isRouteFlood());
    //} else if (data[4] == ANON_REQ_TYPE_*) {   // future type codes
      // TODO
    } else {
      reply_len = 0;  // unknown request type
    }

    if (reply_len == 0) return;   // invalid request

    if (packet->isRouteFlood()) {
      // let this sender know path TO here, so they can use sendDirect(), and ALSO encode the response
      mesh::Packet* path = createPathReturn(sender, secret, packet->path, packet->path_len,
                                            PAYLOAD_TYPE_RESPONSE, reply_data, reply_len);
      if (path) sendFloodReply(path, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
    } else {
      mesh::Packet* reply = createDatagram(PAYLOAD_TYPE_RESPONSE, sender, secret, reply_data, reply_len);
      if (reply) sendFloodReply(reply, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
    }
  }
}

int SensorMesh::searchPeersByHash(const uint8_t* hash) {
  int n = 0;
  for (int i = 0; i < acl.getNumClients() && n < MAX_SEARCH_RESULTS; i++) {
    if (acl.getClientByIdx(i)->id.isHashMatch(hash)) {
      matching_peer_indexes[n++] = i;  // store the INDEXES of matching contacts (for subsequent 'peer' methods)
    }
  }
  return n;
}

void SensorMesh::getPeerSharedSecret(uint8_t* dest_secret, int peer_idx) {
  int i = matching_peer_indexes[peer_idx];
  if (i >= 0 && i < acl.getNumClients()) {
    // lookup pre-calculated shared_secret
    memcpy(dest_secret, acl.getClientByIdx(i)->shared_secret, PUB_KEY_SIZE);
  } else {
    MESH_DEBUG_PRINTLN("getPeerSharedSecret: Invalid peer idx: %d", i);
  }
}

void SensorMesh::sendAckTo(const ClientInfo& dest, uint32_t ack_hash, uint8_t path_hash_size) {
  if (dest.out_path_len == OUT_PATH_UNKNOWN) {
    mesh::Packet* ack = createAck(ack_hash);
    if (ack) sendFloodScoped(default_scope, ack, TXT_ACK_DELAY, path_hash_size);
  } else {
    uint32_t d = TXT_ACK_DELAY;
    if (getExtraAckTransmitCount() > 0) {
      mesh::Packet* a1 = createMultiAck(ack_hash, 1);
      if (a1) sendDirect(a1, dest.out_path, dest.out_path_len, d);
      d += 300;
    }

    mesh::Packet* a2 = createAck(ack_hash);
    if (a2) sendDirect(a2, dest.out_path, dest.out_path_len, d);
  }
}

void SensorMesh::onPeerDataRecv(mesh::Packet* packet, uint8_t type, int sender_idx, const uint8_t* secret, uint8_t* data, size_t len) {
  int i = matching_peer_indexes[sender_idx];
  if (i < 0 || i >= acl.getNumClients()) {
    MESH_DEBUG_PRINTLN("onPeerDataRecv: Invalid sender idx: %d", i);
    return;
  }

  ClientInfo* from = acl.getClientByIdx(i);

  if (type == PAYLOAD_TYPE_REQ) {  // request (from a known contact)
    uint32_t timestamp;
    memcpy(&timestamp, data, 4);

    // ZEPHCORE: requests keep their own mark, so a request cannot lock out login
    // or CLI (LLD 07 section 28).
    if (timestamp > from->last_req_timestamp) {  // prevent replay attacks
      uint8_t reply_len = handleRequest(from, timestamp, data[4], &data[5], len - 5, mesh::maxReplyLen(packet));  // ZEPHCORE: max_len
      if (reply_len == 0) return;  // invalid command

      from->last_req_timestamp = timestamp;  // ZEPHCORE: was last_timestamp
      from->last_activity = getRTCClock()->getCurrentTime();

      if (packet->isRouteFlood()) {
        mesh::Packet* path = createPathReturn(from->id, secret, packet->path, packet->path_len,
                                              PAYLOAD_TYPE_RESPONSE, reply_data, reply_len);
        if (path) sendFloodReply(path, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
      } else {
        mesh::Packet* reply = createDatagram(PAYLOAD_TYPE_RESPONSE, from->id, secret, reply_data, reply_len);
        if (reply) {
          if (from->out_path_len != OUT_PATH_UNKNOWN) {  // we have an out_path, so send DIRECT
            sendDirect(reply, from->out_path, from->out_path_len, SERVER_RESPONSE_DELAY);
          } else {
            sendFloodReply(reply, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
          }
        }
      }
    } else {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: possible replay attack detected");
    }
  } else if (type == PAYLOAD_TYPE_TXT_MSG && len > 5 && from->isAdmin()) {   // a CLI command
    uint32_t sender_timestamp;
    memcpy(&sender_timestamp, data, 4);  // timestamp (by sender's RTC clock - which could be wrong)
    uint8_t flags = (data[4] >> 2);   // message attempt number, and other flags

    // ZEPHCORE: StrHelper::isTextThenPadding (upstream's UTF-8 rule, no control
    // characters; a plain text may carry its attempt number and padding hint).
    if (!StrHelper::isTextThenPadding(&data[5], len - 5, flags == TXT_TYPE_PLAIN)) {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: invalid text payload! (id prefix: %02X:%02X)", from->id.pub_key[0], from->id.pub_key[1]);
      _err_flags |= ERR_EVENT_DIAG1;   // report in next Get Stats
    } else if (_reply_echo.matches(data, 5 + strnlen((const char *)&data[5], len - 5))) {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: text is our own CLI reply");
    } else if (sender_timestamp > from->last_timestamp) {  // prevent replay attacks
      if (flags == TXT_TYPE_PLAIN) {
        bool handled = handleIncomingMsg(*from, sender_timestamp, &data[5], flags, len - 5);
        if (handled) { // if msg was handled then send an ack
          uint32_t ack_hash;    // calc truncated hash of the message timestamp + text + sender pub_key, to prove to sender that we got it
          mesh::Utils::sha256((uint8_t *) &ack_hash, 4, data, 5 + strlen((char *)&data[5]), from->id.pub_key, PUB_KEY_SIZE);

          if (packet->isRouteFlood()) {
            mesh::Packet* path = createPathReturn(from->id, secret, packet->path, packet->path_len,
                                                  PAYLOAD_TYPE_ACK, (uint8_t *) &ack_hash, 4);
            if (path) sendFloodReply(path, TXT_ACK_DELAY, packet->getPathHashSize());
          } else {
            sendAckTo(*from, ack_hash, packet->getPathHashSize());
          }
        }
      } else if (flags == TXT_TYPE_CLI_DATA || flags == TXT_TYPE_CLI_COMMAND) {
        from->last_timestamp = sender_timestamp;
        from->last_activity = getRTCClock()->getCurrentTime();

        data[len] = 0; // need to make a C string again, with null terminator

        uint8_t temp[5 + CLI_REMOTE_REPLY_SIZE];  // ZEPHCORE: the size CommonCLI limits itself to
        char *command = (char *) &data[5];
        char *reply = (char *) &temp[5];
        handleCommand(from, sender_timestamp, command, reply);

        int text_len = strlen(reply);
        if (text_len > 0) {
          uint32_t timestamp = getRTCClock()->getCurrentTimeUnique();
          if (timestamp == sender_timestamp) {
            timestamp++;
          }
          memcpy(temp, &timestamp, 4);   // mostly an extra blob to help make packet_hash unique
          temp[4] = (TXT_TYPE_CLI_DATA << 2);
          _reply_echo.note(temp, 5 + text_len);

          auto reply = createDatagram(PAYLOAD_TYPE_TXT_MSG, from->id, secret, temp, 5 + text_len);
          if (reply) {
            if (from->out_path_len == OUT_PATH_UNKNOWN) {
              sendFloodReply(reply, CLI_REPLY_DELAY_MILLIS, packet->getPathHashSize());
            } else {
              sendDirect(reply, from->out_path, from->out_path_len, CLI_REPLY_DELAY_MILLIS);
            }
          }
        }
      } else {
        MESH_DEBUG_PRINTLN("onPeerDataRecv: unsupported text type received: flags=%02x", (uint32_t)flags);
      }
    } else {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: possible replay attack detected");
    }
  }
}

bool SensorMesh::handleIncomingMsg(ClientInfo& from, uint32_t timestamp, uint8_t* data, uint8_t flags, size_t len) {
  MESH_DEBUG_PRINT("handleIncomingMsg: unhandled msg from ");
  #ifdef MESH_DEBUG
  mesh::Utils::printHex(Serial, from.id.pub_key, PUB_KEY_SIZE);
  Serial.printf(": %s\n", data);
  #endif
  return false;
}

#define CTL_TYPE_NODE_DISCOVER_REQ   0x80
#define CTL_TYPE_NODE_DISCOVER_RESP  0x90

void SensorMesh::onControlDataRecv(mesh::Packet* packet) {
  uint8_t type = packet->payload[0] & 0xF0;    // just test upper 4 bits
  if (type == CTL_TYPE_NODE_DISCOVER_REQ && packet->payload_len >= 6
      && discover_limiter.allow(rtc_clock.getCurrentTime())) {  // ZEPHCORE: rate-limited, as the repeater
    int i = 1;
    uint8_t  filter = packet->payload[i++];
    uint32_t tag;
    memcpy(&tag, &packet->payload[i], 4); i += 4;
    uint32_t since;
    if (packet->payload_len >= i+4) {   // optional since field
      memcpy(&since, &packet->payload[i], 4); i += 4;
    } else {
      since = 0;
    }

    if ((filter & (1 << ADV_TYPE_SENSOR)) != 0 && _prefs.discovery_mod_timestamp >= since) {
      bool prefix_only = packet->payload[0] & 1;
      uint8_t data[6 + PUB_KEY_SIZE];
      data[0] = CTL_TYPE_NODE_DISCOVER_RESP | ADV_TYPE_SENSOR;   // low 4-bits for node type
      data[1] = packet->_snr;   // let sender know the inbound SNR ( x 4)
      memcpy(&data[2], &tag, 4);     // include tag from request, for client to match to
      memcpy(&data[6], self_id.pub_key, PUB_KEY_SIZE);
      auto resp = createControlData(data,  prefix_only ? 6 + 8 : 6 + PUB_KEY_SIZE);
      if (resp) {
        // ZEPHCORE: upstream's spread (0-10 airtimes at txdelay 0.5), not the
        // forward slot draw, as the repeater.
        uint32_t air = _radio->getEstAirtimeFor(resp->getRawLength());
        sendZeroHop(resp, 4 * getRNG()->nextInt(0, 5 * air / 2 + 1));  // apply random delay (widened x4), as multiple nodes can respond to this
      }
    }
  }
}

bool SensorMesh::onPeerPathRecv(mesh::Packet* packet, int sender_idx, const uint8_t* secret, uint8_t* path, uint8_t path_len, uint8_t extra_type, uint8_t* extra, uint8_t extra_len) {
  int i = matching_peer_indexes[sender_idx];
  if (i < 0 || i >= acl.getNumClients()) {
    MESH_DEBUG_PRINTLN("onPeerPathRecv: Invalid sender idx: %d", i);
    return false;
  }

  ClientInfo* from = acl.getClientByIdx(i);

  MESH_DEBUG_PRINTLN("PATH to contact, path_len=%d", (uint32_t) path_len);
  // NOTE: for this impl, we just replace the current 'out_path' regardless, whenever sender sends us a new out_path.
  // FUTURE: could store multiple out_paths per contact, and try to find which is the 'best'(?)
  from->out_path_len = mesh::Packet::copyPath(from->out_path, path, path_len);  // store a copy of path, for sendDirect()
  from->last_activity = getRTCClock()->getCurrentTime();

  // REVISIT: maybe make ALL out_paths non-persisted to minimise flash writes??
  if (from->isAdmin()) {
    // only do saveContacts() (of this out_path change) if this is an admin
    dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);
  }

  // NOTE: no reciprocal path send!!
  return false;
}

void SensorMesh::onAckRecv(mesh::Packet* packet, uint32_t ack_crc) {
  if (num_alert_tasks > 0) {
    auto t = alert_tasks[0];   // check current alert task
    for (int i = 0; i < t->attempt; i++) {
      if (ack_crc == t->expected_acks[i]) {   // matching ACK!
        t->attempt = 4;  // signal to move to next contact
        t->send_expiry = 0;
        packet->markDoNotRetransmit();   // ACK was for this node, so don't retransmit
        return;
      }
    }
  }
}

// ZEPHCORE: ours. Zephyr datastore, our prefs defaults and members.
SensorMesh::SensorMesh(mesh::MainBoard& board, mesh::Radio& radio, mesh::MillisecondClock& ms, mesh::RNG& rng, mesh::RTCClock& rtc, mesh::MeshTables& tables)
     : mesh::Mesh(radio, ms, rng, rtc, *new StaticPoolPacketManager(), tables),
      _board(board),
      _cli(board, rtc, sensors, &region_map, &acl, &_prefs, this),
      telemetry(MAX_PACKET_PAYLOAD - 4),
      region_map(key_store), temp_map(key_store),
      login_fail_limiter(4, 180),  // 4 wrong passwords per 180 s, as the repeater (MeshCore#2556)
      discover_limiter(4, 120)
{
  _store = nullptr;
  next_local_advert = next_flood_advert = 0;
  dirty_contacts_expiry = 0;
  last_read_time = 0;
  read_interval_secs = SENSOR_READ_INTERVAL_SECS;
  num_alert_tasks = 0;
  set_radio_at = revert_radio_at = 0;
  recv_pkt_region = NULL;
  recv_pkt_unscoped_flood = false;
  region_load_active = false;
  memset(default_scope.key, 0, sizeof(default_scope.key));

  initNodePrefs(&_prefs);
  strcpy(_prefs.node_name, "Sensor");
  _prefs.advert_loc_policy = ADVERT_LOC_PREFS;
  _prefs.disable_fwd = 1;      // an endpoint; allowPacketForward() refuses anyway
  _prefs.flood_advert_interval = 0;  // upstream's sensor value: no periodic flood advert (initNodePrefs: 47 h)
  _prefs.gps_interval = CONFIG_ZEPHCORE_REPEATER_GPS_INTERVAL_SEC;  // as the room server
  _prefs.gps_enabled = 1;      // GPS on for time sync and position (upstream: 0)
  _prefs.gps_enabled_set = 1;
}

// ZEPHCORE: ours. Zephyr storage; the radio is set up by server_main_common.cpp.
void SensorMesh::begin(RepeaterDataStore* store) {
  _store = store;
  /* Prefs and identity are loaded by the caller before begin(). */
  mesh::Mesh::begin();
  acl.load(_store->getFS(), self_id);
  /* last_timestamp is RAM only: every client starts at the boot clock less
   * REPLAY_BOOT_SLACK (devdocs/lld/07-server-roles.md section 22). */
  {
    uint32_t now = getRTCClock()->getCurrentTime();
    _replay_floor = now > REPLAY_BOOT_SLACK ? now - REPLAY_BOOT_SLACK : 0;
    for (int i = 0; i < acl.getNumClients(); i++) {
      acl.getClientByIdx(i)->last_timestamp = _replay_floor;
      acl.getClientByIdx(i)->last_req_timestamp = _replay_floor;
    }
  }
  region_map.load(_store->getFS());

  // establish default-scope
  {
    RegionEntry* r = region_map.getDefaultRegion();
    if (r) {
      region_map.getTransportKeysFor(*r, &default_scope, 1);
    }
  }

  updateAdvertTimer();
  updateFloodAdvertTimer();

  _board.setAdcMultiplier(_prefs.adc_multiplier);

  LOG_INF("SensorMesh started: %s (freq=%.2f bw=%.0f sf=%d cr=%d)",
    _prefs.node_name, (double)_prefs.freq, (double)_prefs.bw, _prefs.sf, _prefs.cr);
}

// ZEPHCORE: ours. Through RepeaterDataStore.
bool SensorMesh::formatFileSystem() {
  return _store ? _store->formatFileSystem() : false;
}

// ZEPHCORE: ours. Through RepeaterDataStore.
void SensorMesh::saveIdentity(const mesh::LocalIdentity& new_id) {
  if (_store) {
    _store->saveIdentity(new_id);
  }
}

void SensorMesh::applyTempRadioParams(float freq, float bw, uint8_t sf, uint8_t cr, int timeout_mins) {
  set_radio_at = futureMillis(2000);   // give CLI reply some time to be sent back, before applying temp radio params
  pending_freq = freq;
  pending_bw = bw;
  pending_sf = sf;
  pending_cr = cr;

  revert_radio_at = futureMillis(2000 + timeout_mins*60*1000);   // schedule when to revert radio params
}

void SensorMesh::sendFloodScoped(const TransportKey& scope, mesh::Packet* pkt, uint32_t delay_millis, uint8_t path_hash_size) {
  if (scope.isNull()) {
    sendFlood(pkt, delay_millis, path_hash_size);
  } else {
    uint16_t codes[2];
    codes[0] = scope.calcTransportCode(pkt);
    codes[1] = 0;  // REVISIT: set to 'home' Region, for sender/return region?
    sendFlood(pkt, codes, delay_millis, path_hash_size);
  }
}

// ZEPHCORE: ours. An explicit unscoped-flood flag instead of isWildcard() (UPSTREAM_TRACKER fad11c90).
void SensorMesh::sendFloodReply(mesh::Packet* packet, unsigned long delay_millis, uint8_t path_hash_size) {
  TransportKey req_scope;
  bool req_scope_known = recv_pkt_region != NULL && !recv_pkt_region->isWildcard()
                      && region_map.getTransportKeysFor(*recv_pkt_region, &req_scope, 1) > 0;

  switch (mesh::chooseReplyScope(req_scope_known, recv_pkt_unscoped_flood, !default_scope.isNull())) {
    case mesh::REPLY_SCOPE_REQUEST:
      sendFloodScoped(req_scope, packet, delay_millis, path_hash_size);   // reply with same scope as request
      break;
    case mesh::REPLY_SCOPE_DEFAULT:
      // requester's scope is unknown: DIRECT request (no transport codes), or code matched no Region.
      // un-scoped would be dropped at hop 0 by repeaters running flood.max.unscoped=0
      sendFloodScoped(default_scope, packet, delay_millis, path_hash_size);
      break;
    case mesh::REPLY_SCOPE_NONE:
      sendFlood(packet, delay_millis, path_hash_size);   // send un-scoped
      break;
  }
}

void SensorMesh::sendSelfAdvertisement(int delay_millis, bool flood) {
  mesh::Packet* pkt = createSelfAdvert();
  if (pkt) {
    if (flood) {
      sendFloodScoped(default_scope, pkt, delay_millis, _prefs.path_hash_mode + 1);
    } else {
      sendZeroHop(pkt, delay_millis);
    }
  } else {
    MESH_DEBUG_PRINTLN("ERROR: unable to create advertisement packet!");
  }
}

void SensorMesh::updateAdvertTimer() {
  if (_prefs.advert_interval > 0) {  // schedule local advert timer
    next_local_advert = futureMillis( ((uint32_t)_prefs.advert_interval) * 2 * 60 * 1000);
  } else {
    next_local_advert = 0;  // stop the timer
  }
}
void SensorMesh::updateFloodAdvertTimer() {
  if (_prefs.flood_advert_interval > 0) {  // schedule flood advert timer
    next_flood_advert = futureMillis( ((uint32_t)_prefs.flood_advert_interval) * 60 * 60 * 1000);
  } else {
    next_flood_advert = 0;  // stop the timer
  }
}

// ZEPHCORE: ours. No runtime TX-power API: the radio takes it from the prefs.
void SensorMesh::setTxPower(int8_t power_dbm) {
  LOG_INF("TX power %d dBm requested (configured via board defconfig)", power_dbm);
}

// ZEPHCORE: ours. Our board handle.
void SensorMesh::formatStatsReply(char *reply) {
  StatsFormatHelper::formatCoreStats(reply, _board, *_ms, _err_flags, _mgr);
}

// ZEPHCORE: ours. StatsFormatHelper over the LoRa adapter.
void SensorMesh::formatRadioStatsReply(char *reply) {
  StatsFormatHelper::formatRadioStats(reply, _radio, getRadioDriver(_radio), getTotalAirTime(), getReceiveAirTime());
}

// ZEPHCORE: ours. StatsFormatHelper over the LoRa adapter.
void SensorMesh::formatPacketStatsReply(char *reply) {
  StatsFormatHelper::formatPacketStats(reply, getRadioDriver(_radio), getNumSentFlood(), getNumSentDirect(),
                                       getNumRecvFlood(), getNumRecvDirect());
}

float SensorMesh::getTelemValue(uint8_t channel, uint8_t type) {
  return findTelemValue(telemetry.getBuffer(), telemetry.getSize(), channel, type, 0.0f);
}

// ZEPHCORE: ours. As getTelemValue(), but tells a value that is absent from the
// last read from one that reads 0.
bool SensorMesh::findTelemValueIf(uint8_t channel, uint8_t type, float& value) {
  const uint8_t* p = findTelemValueRaw(telemetry.getBuffer(), telemetry.getSize(), channel, type);
  if (p == NULL) return false;
  value = LPPData::getFloat(p, LPPData::getDataSize(type), LPPData::getMultiplier(type), LPPData::isSigned(type));
  return true;
}

bool  SensorMesh::getGPS(uint8_t channel, float& lat, float& lon, float& alt) {
  if (channel == TELEM_CHANNEL_SELF) {
    lat = sensors.node_lat;
    lon = sensors.node_lon;
    alt = sensors.node_altitude;
    return true;
  }
  // REVISIT: custom GPS channels??
  return false;
}

void SensorMesh::loop() {
  mesh::Mesh::loop();

  if (next_flood_advert && millisHasNowPassed(next_flood_advert)) {
    mesh::Packet* pkt = createSelfAdvert();
    unsigned long delay_millis = 0;
    if (pkt) sendFloodScoped(default_scope, pkt, delay_millis, _prefs.path_hash_mode + 1);

    updateFloodAdvertTimer();   // schedule next flood advert
    updateAdvertTimer();   // also schedule local advert (so they don't overlap)
  } else if (next_local_advert && millisHasNowPassed(next_local_advert)) {
    mesh::Packet* pkt = createSelfAdvert();
    if (pkt) sendZeroHop(pkt);

    updateAdvertTimer();   // schedule next local advert
  }

  if (set_radio_at && millisHasNowPassed(set_radio_at)) {   // apply pending (temporary) radio params
    set_radio_at = 0;  // clear timer
    getRadioDriver(_radio).setRadioOverride(pending_freq, pending_bw, pending_sf, pending_cr);  // ZEPHCORE: the adapter's override
    MESH_DEBUG_PRINTLN("Temp radio params");
  }

  if (revert_radio_at && millisHasNowPassed(revert_radio_at)) {   // revert radio params to orig
    revert_radio_at = 0;  // clear timer
    getRadioDriver(_radio).clearRadioOverride();  // ZEPHCORE: the adapter's override
    MESH_DEBUG_PRINTLN("Radio params restored");
  }

  uint32_t curr = getRTCClock()->getCurrentTime();
  if (curr >= last_read_time + read_interval_secs) {  // ZEPHCORE: was SENSOR_READ_INTERVAL_SECS, now settable
    telemetry.reset(mesh::MAX_DATAGRAM_DATA - 8);  // ZEPHCORE: what a push carries
    telemetry.addVoltage(TELEM_CHANNEL_SELF, (float)_board.getBattMilliVolts() / 1000.0f);  // ZEPHCORE: _board
    // query other sensors -- target specific
    sensors.querySensors(0xFF, telemetry);  // allow all telemetry permissions
  	// This MCU temperature will be overridden by external sensors (if any)
    float temperature = _board.getMCUTemperature();  // ZEPHCORE: _board
    if (!isnan(temperature)) {   // Supported boards with built-in temperature sensor. ESP32-C3 may return NAN
      telemetry.addTemperature(TELEM_CHANNEL_SELF, temperature);    // Built-in MCU Temperature
    }

    // compare with previous telemetry, check if any deltas are greater than subscriber minimums
    for (int i = 0; i < acl.getNumClients(); i++) {
      auto c = acl.getClientByIdx(i);
      if (c->permissions == 0 || c->extra.sensor.scope_region_id == 0 || c->extra.sensor.min_deltas_len == 0) continue;  // skip deleted entries, or Not subscribed to deltas
      RegionEntry* r = region_map.findById(c->extra.sensor.scope_region_id);
      if (r == NULL) continue;   // unknown region scope
      if (curr > c->extra.sensor.expiry_timestamp) continue;  // subscription now expired
      if (telemHasChanged(c)) {
        TransportKey scope;
        if (region_map.getTransportKeysFor(*r, &scope, 1) > 0) {
          uint8_t tlen;
          memcpy(reply_data, &c->extra.sensor.push_tag, 4);
          uint32_t timestamp = getRTCClock()->getCurrentTimeUnique();
          memcpy(&reply_data[4], &timestamp, 4);
          if (c->shared_login) {
            tlen = copyTelemWithoutGPS(&reply_data[8], telemetry.getBuffer(), telemetry.getSize());   // shared read-only password, no location
          } else {
            tlen = telemetry.getSize();
            memcpy(&reply_data[8], telemetry.getBuffer(), tlen);
          }

          mesh::Packet* reply = createDatagram(PAYLOAD_TYPE_RESPONSE, c->id, c->shared_secret, reply_data, 8 + tlen);
          if (reply) {
            if (c->out_path_len != OUT_PATH_UNKNOWN) {  // we have an out_path, so send DIRECT
              sendDirect(reply, c->out_path, c->out_path_len, 0);
            } else {
              sendFloodScoped(scope, reply, 0, _prefs.path_hash_mode + 1);
            }
          }
        }
      }
    }

    onSensorDataRead();

    last_read_time = curr;
  }

  // check the alert send queue
  if (num_alert_tasks > 0) {
    auto t = alert_tasks[0];   // process head of queue

    if (millisHasNowPassed(t->send_expiry)) {  // next send needed?
      if (t->attempt >= 4) {  // max attempts reached, try next contact
        t->curr_contact_idx++;
        if (t->curr_contact_idx >= acl.getNumClients()) {  // no more contacts to try?
          num_alert_tasks--;   // remove t from queue
          for (int i = 0; i < num_alert_tasks; i++) {
            alert_tasks[i] = alert_tasks[i + 1];
          }
        } else {
          auto c = acl.getClientByIdx(t->curr_contact_idx);
          uint16_t pri_mask = (t->pri == HIGH_PRI_ALERT) ? PERM_RECV_ALERTS_HI : PERM_RECV_ALERTS_LO;

          if (c->permissions & pri_mask) {   // contact wants alert
            // reset attempts
            t->attempt = (t->pri == LOW_PRI_ALERT) ? 3 : 0;   // Low pri alerts, start at attempt #3 (ie. only make ONE attempt)
            t->timestamp = getRTCClock()->getCurrentTimeUnique();   // need unique timestamp per contact

            sendAlert(c, t);  // NOTE: modifies attempt, expected_acks[] and send_expiry
          } else {
            // next contact tested in next ::loop()
          }
        }
      } else if (t->curr_contact_idx < acl.getNumClients()) {
        auto c = acl.getClientByIdx(t->curr_contact_idx);   // send next attempt
        sendAlert(c, t);  // NOTE: modifies attempt, expected_acks[] and send_expiry
      } else {
        // contact list has likely been modified while waiting for alert ACK, cancel this task
        t->attempt = 4;   // next ::loop() will remove t from queue
      }
    }
  }

  // pending dirty contacts write needed?
  if (dirty_contacts_expiry && millisHasNowPassed(dirty_contacts_expiry)) {
    acl.save(_store->getFS());  // ZEPHCORE: through RepeaterDataStore
    dirty_contacts_expiry = 0;
  }

  timeSyncTick();  // ZEPHCORE
}


/* ---- ZEPHCORE: methods upstream does not have ---- */

void SensorMesh::flushPendingWrites() {
  if (_store && dirty_contacts_expiry) {
    acl.save(_store->getFS());
    dirty_contacts_expiry = 0;
  }
}

void SensorMesh::savePrefs() {
  if (_store) {
    _store->savePrefs(_prefs);
  }
}

void SensorMesh::clearStats() {
  auto& radio_driver = getRadioDriver(_radio);
  radio_driver.resetStats();
  radio_driver.resetDutyCycleTimeoutRestarts();
  resetStats();
  ((SimpleMeshTables *)getTables())->resetStats();
}

bool SensorMesh::setRxBoostedGain(bool enable) {
  return getRadioDriver(_radio).setRxBoost(enable);
}

bool SensorMesh::setFemRxGain(bool enable) {
  return getRadioDriver(_radio).setFemRxEnable(enable);
}

bool SensorMesh::configSideDetectors(const uint8_t* sfs, uint8_t num) {
  return getRadioDriver(_radio).configSideDetectors(sfs, num);
}

void SensorMesh::freezeRadioParams(float freq, float bw, uint8_t sf, uint8_t cr) {
  auto& radio = getRadioDriver(_radio);
  if (!radio.hasRadioOverride()) {
    /* Holds the radio on the preset it is already running while _prefs move
     * ahead of it, so the learned CAD offset still applies. */
    radio.setRadioOverride(freq, bw, sf, cr, /*visiting_new_preset=*/false);
  }
}

uint32_t SensorMesh::getDutyCycleTimeoutRestarts() const {
  return getRadioDriver(_radio).getDutyCycleTimeoutRestarts();
}

void SensorMesh::resetDutyCycleTimeoutRestarts() {
  getRadioDriver(_radio).resetDutyCycleTimeoutRestarts();
}

const char* SensorMesh::getLogDateTime() {
  static char tmp[48];
  uint32_t now = getRTCClock()->getCurrentTime();
  time_t t = (time_t)now;
  struct tm* tm = gmtime(&t);
  if (tm) {
    snprintf(tmp, sizeof(tmp), "%02d:%02d:%02d - %d/%d/%d U",
      tm->tm_hour, tm->tm_min, tm->tm_sec,
      tm->tm_mday, tm->tm_mon + 1, tm->tm_year + 1900);
  } else {
    snprintf(tmp, sizeof(tmp), "%u", now);
  }
  return tmp;
}

void SensorMesh::logRxRaw(float snr, float rssi, const uint8_t raw[], int len) {
#if IS_ENABLED(CONFIG_ZEPHCORE_PACKET_LOGGING)
  static char hex_buf[MAX_TRANS_UNIT * 2 + 1];
  mesh::Utils::toHex(hex_buf, raw, len);
  zc_console_line_start();
  printk("%s RAW: %s\n", getLogDateTime(), hex_buf);
#endif
  (void)snr;
  (void)rssi;
  (void)raw;
  (void)len;
}

void SensorMesh::logRx(mesh::Packet* pkt, int len, float score) {
  packet_log_rx(getLogDateTime(), pkt, _radio->getLastRSSI(), score, _radio->getEstAirtimeFor(len));
}

void SensorMesh::logTx(mesh::Packet* pkt, int len) {
  (void)len;
  packet_log_tx(getLogDateTime(), pkt);
}

void SensorMesh::logTxFail(mesh::Packet* pkt, int len) {
  (void)pkt;
  (void)len;
}

void SensorMesh::logTxAttempt(const mesh::Packet* pkt, const char* outcome, uint32_t retry_ms) {
  packet_log_lbt(outcome, pkt, getLbtRefusals(), retry_ms, _radio->getNoiseFloor(), _mgr);
}

/* A continuation line during `region load` (started by startRegionsLoad()). */
void SensorMesh::handleRegionLoadLine(ClientInfo* from, uint32_t sender_timestamp, char* command, char* reply) {
  if (StrHelper::isBlank(command)) {
    region_map = temp_map;
    region_load_active = false;
    sprintf(reply, "OK - loaded %d regions", region_map.getCount());
  } else {
    char* np = command;
    while (*np == ' ') np++;
    int indent = np - command;

    /* An unindented, name-like line is a typed command, not a region row: abort
     * the load without committing and run the command. Must come before the
     * name-terminator write below. */
    if (indent == 0 && RegionMap::is_name_char((uint8_t)*np)) {
      region_load_active = false;
      handleCommand(from, sender_timestamp, command, reply);
      return;
    }

    char* ep = np;
    while (RegionMap::is_name_char(*ep)) ep++;
    if (*ep) { *ep++ = 0; }

    while (*ep && *ep != 'F') ep++;

    if (indent > 0 && indent < 8 && strlen(np) > 0) {
      auto parent = load_stack[indent - 1];
      if (parent) {
        auto old = region_map.findByName(np);
        auto nw = temp_map.putRegion(np, parent->id, old ? old->id : 0);
        if (nw) {
          nw->flags = old ? old->flags : (*ep == 'F' ? 0 : REGION_DENY_FLOOD);
          load_stack[indent] = nw;
        }
      }
    }
    reply[0] = 0;
  }
}

void SensorMesh::onAdvertRecv(mesh::Packet* packet, const mesh::Identity& id, uint32_t timestamp,
                              const uint8_t* app_data, size_t app_data_len) {
  (void)app_data; (void)app_data_len;
  /* Share rebroadcasts (transport codes {0,0}) replay stale stored adverts. */
  if (packet->hasTransportCodes() &&
      packet->transport_codes[0] == 0 && packet->transport_codes[1] == 0) {
    return;
  }
  _timesync.onAdvertHeard(id.pub_key, timestamp, packet->getPathHashCount(),
                          (uint32_t)(k_uptime_get() / 1000));
}

void SensorMesh::timeSyncTick() {
  if (!_prefs.meshtimesync) return;
  if (!_timesync.runTick(*getRTCClock())) return;

  /* A forward step moves wall-clock-anchored bookkeeping with it; a backward
   * correction is slewed, so those stamps stay. 0 = unset sentinel. */
  int64_t delta = _timesync.lastStepDelta();
  if (delta > 0) {
    for (int i = 0; i < acl.getNumClients(); i++) {
      ClientInfo* c = acl.getClientByIdx(i);
      if (c->last_activity == 0) continue;
      c->last_activity += (uint32_t)delta;
    }
  }
}

uint32_t SensorMesh::msUntilNextMaintenance() {
  uint32_t now = (uint32_t)_ms->getMillis();
  uint32_t next = mesh::Mesh::msUntilNextMaintenance();

  if (next_flood_advert) {
    next = mesh::maintenanceSooner(next, mesh::maintenanceUntil(now, next_flood_advert));
  }
  if (next_local_advert) {
    next = mesh::maintenanceSooner(next, mesh::maintenanceUntil(now, next_local_advert));
  }
  if (set_radio_at) {
    next = mesh::maintenanceSooner(next, mesh::maintenanceUntil(now, set_radio_at));
  }
  if (revert_radio_at) {
    next = mesh::maintenanceSooner(next, mesh::maintenanceUntil(now, revert_radio_at));
  }
  if (dirty_contacts_expiry) {
    next = mesh::maintenanceSooner(next, mesh::maintenanceUntil(now, dirty_contacts_expiry));
  }

  /* The sensor read, in RTC seconds as loop() tests it. */
  {
    uint32_t curr = getRTCClock()->getCurrentTime();
    uint32_t due = last_read_time + read_interval_secs;
    next = mesh::maintenanceSooner(next, curr >= due ? 0 : (due - curr) * 1000);
  }

  /* The head of the alert queue. loop() steps one contact per pass while its
   * send_expiry has passed (upstream's "next contact tested in next ::loop()"),
   * so that is due now, not at the next unrelated wake. */
  if (num_alert_tasks > 0) {
    unsigned long expiry = alert_tasks[0]->send_expiry;
    next = mesh::maintenanceSooner(next, millisHasNowPassed(expiry) ? 0 : mesh::maintenanceUntil(now, expiry));
  }

  if (_prefs.meshtimesync) {
    next = mesh::maintenanceSooner(next, _timesync.msUntilNextEval((uint32_t)(k_uptime_get() / 1000)));
  }
  return next;
}
