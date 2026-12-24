#include "RepeaterMesh.h"
//#include <algorithm>  // ZEPHCORE: not in Zephyr's minimal C++, see simple_sort

// ZEPHCORE: platform includes and helpers.
#include <mesh/Utils.h>
#include <Serial.h>
#include <helpers/AdvertDataHelpers.h>
#include <helpers/TxtDataHelpers.h>
#include <helpers/MeshcoreJson.h>
#include <adapters/radio/LoRaRadio.h>
#include <adapters/datastore/ZephyrFsUtil.h>
#include <adapters/sensors/ZephyrSensorManager.h>
#include <adapters/gps/ZephyrGPSManager.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/lora.h>
#include <zephyr/fs/fs.h>
#include <zephyr/logging/log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if IS_ENABLED(CONFIG_ZEPHCORE_REPEATER_UPLINK) && IS_ENABLED(CONFIG_MQTT_LIB)
#include "observer_creds.h"
#include <ZephyrWiFiStation.h>
#include <ZephyrMQTTPublisher.h>
#endif
#include <helpers/PacketLog.h>

/* Helper to get radio driver for stats — uses LoRaRadio (works for SX126x and LR1110) */
static inline mesh::LoRaRadio& getRadioDriver(mesh::Radio* radio) {
  return *static_cast<mesh::LoRaRadio*>(radio);
}

/* Simple sort helper since <algorithm> is not available in Zephyr minimal C++ */
template<typename T, typename Comparator>
static void simple_sort(T* arr, int count, Comparator cmp) {
  for (int i = 0; i < count - 1; i++) {
    for (int j = i + 1; j < count; j++) {
      if (cmp(arr[j], arr[i])) {
        T temp = arr[i];
        arr[i] = arr[j];
        arr[j] = temp;
      }
    }
  }
}

LOG_MODULE_REGISTER(zephcore_repeater, CONFIG_ZEPHCORE_MAIN_LOG_LEVEL);

#if IS_ENABLED(CONFIG_ZEPHCORE_REPEATER_UPLINK) && IS_ENABLED(CONFIG_MQTT_LIB)
#define UPLINK_STATUS_INTERVAL_MS 300000
static RepeaterMesh *s_uplink_mesh;
/* Runs on the WiFi thread; the mesh time-sync module is main-thread-only, so
 * flag the trusted sync and let loop() arm suppression + drift envelope. */
static atomic_t s_uplink_sntp_pending;
static void uplink_time_sync_cb(uint32_t unix_ts)
{
  if (s_uplink_mesh) {
    s_uplink_mesh->getRTCClock()->setCurrentTime(unix_ts);
    atomic_set(&s_uplink_sntp_pending, 1);
    /* Wake the main loop rather than waiting for its next deadline. */
    s_uplink_mesh->notifyWake();
  }
}
#endif

static void radio_set_tx_power(uint8_t power_dbm) {
  /* TX power is configured as part of lora_config() in radio_set_params
   * The Zephyr LoRa driver doesn't have a separate lora_set_tx_power API.
   * Instead, we log that TX power setting is requested. The actual power
   * is set in the board defconfig via CONFIG_LORA_TX_POWER. */
  LOG_INF("TX power %d dBm requested (configured via board defconfig)", power_dbm);
}

// ZEPHCORE: upstream's variant-global rtc_clock is the mesh's own clock here.
#define rtc_clock (*getRTCClock())

/* ------------------------------ Config -------------------------------- */

#ifndef LORA_FREQ
  #define LORA_FREQ 915.0
#endif
#ifndef LORA_BW
  #define LORA_BW 250
#endif
#ifndef LORA_SF
  #define LORA_SF 10
#endif
#ifndef LORA_CR
  #define LORA_CR 5
#endif
#ifndef LORA_TX_POWER
  #define LORA_TX_POWER 20
#endif

#ifndef ADVERT_NAME
  #define ADVERT_NAME "repeater"
#endif
#ifndef ADVERT_LAT
  #define ADVERT_LAT 0.0
#endif
#ifndef ADVERT_LON
  #define ADVERT_LON 0.0
#endif

#ifndef ADMIN_PASSWORD
  #define ADMIN_PASSWORD "password"
#endif

#ifndef SERVER_RESPONSE_DELAY
  #define SERVER_RESPONSE_DELAY 0
#endif

#ifndef TXT_ACK_DELAY
  #define TXT_ACK_DELAY 0
#endif

#define FIRMWARE_VER_LEVEL       2

#define REQ_TYPE_GET_STATUS         0x01 // same as _GET_STATS
#define REQ_TYPE_KEEP_ALIVE         0x02
#define REQ_TYPE_GET_TELEMETRY_DATA 0x03
#define REQ_TYPE_GET_ACCESS_LIST    0x05
#define REQ_TYPE_GET_NEIGHBOURS     0x06
#define REQ_TYPE_GET_OWNER_INFO     0x07     // FIRMWARE_VER_LEVEL >= 2

#define RESP_SERVER_LOGIN_OK        0 // response to ANON_REQ

#define ANON_REQ_TYPE_REGIONS      0x01
#define ANON_REQ_TYPE_OWNER        0x02
#define ANON_REQ_TYPE_BASIC        0x03   // just remote clock

#define CLI_REPLY_DELAY_MILLIS      0   // the reply queues behind its ACK at the same priority

#define LAZY_CONTACTS_WRITE_DELAY    5000
#define REPLAY_BOOT_SLACK            10   // seconds below the boot clock where replay marks start

void RepeaterMesh::putNeighbour(const mesh::Identity &id, uint32_t timestamp, float snr) {
#if MAX_NEIGHBOURS // check if neighbours enabled
  // find existing neighbour, else use least recently updated
  uint32_t oldest_timestamp = 0xFFFFFFFF;
  NeighbourInfo *neighbour = &neighbours[0];
  for (int i = 0; i < MAX_NEIGHBOURS; i++) {
    // if neighbour already known, we should update it
    if (id.matches(neighbours[i].id)) {
      neighbour = &neighbours[i];
      break;
    }

    // otherwise we should update the least recently updated neighbour
    if (neighbours[i].heard_timestamp < oldest_timestamp) {
      neighbour = &neighbours[i];
      oldest_timestamp = neighbour->heard_timestamp;
    }
  }

  // update neighbour info
  neighbour->id = id;
  neighbour->advert_timestamp = timestamp;
  neighbour->heard_timestamp = getRTCClock()->getCurrentTime();
  neighbour->snr = (int8_t)(snr * 4);
  neighbour->side = _side;  // ZEPHCORE
#endif
}

// ZEPHCORE: ours. A repeater has one side, so this never changes anything there.
void RepeaterMesh::noteClientSide(ClientInfo* client) {
  if (client->side != _side) {
    client->side = _side;
    client->out_path_len = OUT_PATH_UNKNOWN;
  }
}

// ZEPHCORE: ours. Login bookkeeping differs (see body).
uint8_t RepeaterMesh::handleLoginReq(const mesh::Identity& sender, const uint8_t* secret, uint32_t sender_timestamp, const uint8_t* data, bool is_flood) {
  ClientInfo* client = nullptr;

  if (data[0] == 0) {
    client = acl.getClient(sender.pub_key, PUB_KEY_SIZE);
  }

  if (client == nullptr) {
    uint8_t perms;

    /* No password is compared, the right one included, while the failed-login
     * limit is spent: otherwise guessing is limited by airtime only. */
    if (login_fail_limiter.blocked(getRTCClock()->getCurrentTime())) {
      LOG_WRN("Login rate-limited (failed attempts exceeded)");
      return 0;
    }

    /* Constant-time comparison: zero-pad both the received and the stored
     * passwords into cleared buffers (up to the NUL) and compare full-width.
     * The stored buffer can carry garbage past the NUL. */
    uint8_t received[sizeof(_prefs.password)] = {0};
    uint8_t admin_pw[sizeof(_prefs.password)] = {0};
    uint8_t guest_pw[sizeof(_prefs.guest_password)] = {0};
    uint8_t ro_pw[sizeof(_prefs.ro_password)] = {0};
    size_t r_len = strnlen((const char *)data, sizeof(received) - 1);
    memcpy(received, data, r_len);
    memcpy(admin_pw, _prefs.password, strnlen(_prefs.password, sizeof(admin_pw) - 1));
    memcpy(guest_pw, _prefs.guest_password, strnlen(_prefs.guest_password, sizeof(guest_pw) - 1));
    memcpy(ro_pw, _prefs.ro_password, strnlen(_prefs.ro_password, sizeof(ro_pw) - 1));

    bool admin_match = mesh::Utils::constantTimeEqual(received,
                  admin_pw,
                  sizeof(received));
    bool guest_match = mesh::Utils::constantTimeEqual(received,
                  guest_pw,
                  sizeof(received));
    /* An empty read-only password disables read-only logins. */
    bool ro_match = mesh::Utils::constantTimeEqual(received, ro_pw, sizeof(received)) &&
                    _prefs.ro_password[0] != 0;

    /* An empty stored admin password matches nothing: an empty login is a guest
     * login, and admin is then reached only through the ACL. */
    if (_prefs.password[0] == 0) admin_match = false;

    /* An empty stored guest password means open guest access on a repeater, as
     * Arduino MeshCore. Deliberately not what RoomServerMesh does, where it
     * disables guest access. A repeater guest gets login plus status/telemetry. */

    if (admin_match) {
      perms = PERM_ACL_ADMIN;
    } else if (ro_match) {
      perms = PERM_ACL_READ_ONLY;
    } else if (guest_match) {
      perms = PERM_ACL_GUEST;
    } else {
      /* Apply global failed-login rate limit. The check itself is
       * unconditional regardless of admin/guest path so its timing
       * doesn't leak which credential the attempt was closer to. */
      if (!login_fail_limiter.allow(getRTCClock()->getCurrentTime())) {
        LOG_WRN("Login rate-limited (failed attempts exceeded)");
      } else {
        LOG_WRN("Invalid password");
      }
      return 0;
    }

    bool shared_pw = perms != PERM_ACL_ADMIN;
    client = acl.putClient(sender, 0, shared_pw);
    if (client == NULL) return 0;  // table full of admins (or of saved entries, for a shared password)
    if (client->last_timestamp < _replay_floor) client->last_timestamp = _replay_floor;  // a new entry too
    if (sender_timestamp <= client->last_timestamp) {
      LOG_WRN("Possible login replay attack!");
      return 0;
    }

    LOG_INF("Login success");
    /* What save() stores that a login can change: a new entry (permissions
     * 0 until set below), the role, the secret. last_timestamp and
     * last_activity are RAM-only. */
    uint8_t prev_perms = client->permissions;
    bool secret_changed = memcmp(client->shared_secret, secret, PUB_KEY_SIZE) != 0;

    client->last_timestamp = sender_timestamp;
    client->last_req_timestamp = sender_timestamp;  // a login clears a forged request mark
    client->last_activity = getRTCClock()->getCurrentTime();
    /* A guest or read-only (shared) password never changes a saved entry:
     * an admin or a `setperm` role keeps its rights, and only the CLI revokes
     * them. The admin password sets admin. */
    if (!shared_pw || client->permissions == 0 || client->shared_login) {
      client->permissions &= ~PERM_ACL_ROLE_MASK;
      client->permissions |= perms;
      client->shared_login = shared_pw;
    }
    memcpy(client->shared_secret, secret, PUB_KEY_SIZE);

    if (client->isAdmin() && (client->permissions != prev_perms || secret_changed)) {
      /* Flush admin sessions now, not on the lazy timer: the entry carries the
       * session's shared secret, and losing it to a power cut locks the client out.
       * Only when the stored entry changed. */
      if (_store) {
        acl.save(_store->getFS());
        dirty_contacts_expiry = 0;
      } else if (!dirty_contacts_expiry) {
        dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);
      }
    }
  } else if (sender_timestamp > client->last_timestamp) {
    // ZEPHCORE: a fresh re-login of a known client (blank password) clears a forged
    // request mark. It proves no password, so it never moves last_timestamp: the
    // mark of CLI and login (LLD 07 section 28).
    client->last_req_timestamp = sender_timestamp;
  } else {
    // ZEPHCORE: a blank re-login at or below the mark is a replay: no reply, so no
    // path return echoing its outer path.
    LOG_WRN("Possible login replay attack!");
    return 0;
  }

  noteClientSide(client);  // ZEPHCORE
  if (is_flood) {
    client->out_path_len = OUT_PATH_UNKNOWN;
  }

  uint32_t now = getRTCClock()->getCurrentTimeUnique();
  memcpy(reply_data, &now, 4);
  reply_data[4] = RESP_SERVER_LOGIN_OK;
  reply_data[5] = 0;
  reply_data[6] = client->isAdmin() ? 1 : 0;
  reply_data[7] = client->permissions;
  getRNG()->random(&reply_data[8], 4);
  reply_data[12] = FIRMWARE_VER_LEVEL;

  return 13;
}

// ZEPHCORE: ours. Reply path bounded by the bytes actually received.
uint8_t RepeaterMesh::handleAnonRegionsReq(const mesh::Identity& sender, uint32_t sender_timestamp, const uint8_t* data, size_t data_len) {
  if (anon_limiter.allow(getRTCClock()->getCurrentTime())) {
    if (data_len < 1) return 0;
    reply_path_len = *data++;
    data_len--;
    /* data is anon-req-supplied; bound copy with remaining data_len.
     * If the claimed path is longer than the bytes provided, copyPath
     * rejects (returns 0) and leaves reply_path stale — fall back to a
     * flood reply instead of emitting a corrupt direct path (F2).
     * path_len == 0 is a valid zero-hop direct reply, so don't treat
     * its (also-0) return as a rejection. */
    if (reply_path_len != 0 &&
        mesh::Packet::copyPath(reply_path, data, data_len, reply_path_len) == 0) {
      reply_path_len = OUT_PATH_UNKNOWN;
    }

    memcpy(reply_data, &sender_timestamp, 4);
    uint32_t now = getRTCClock()->getCurrentTime();
    memcpy(&reply_data[4], &now, 4);

    return 8 + region_map.exportNamesTo((char*)&reply_data[8], mesh::MAX_DATAGRAM_DATA - 8, REGION_DENY_FLOOD);
  }
  return 0;
}

// ZEPHCORE: ours. Reply path bounded by the bytes actually received.
uint8_t RepeaterMesh::handleAnonOwnerReq(const mesh::Identity& sender, uint32_t sender_timestamp, const uint8_t* data, size_t data_len) {
  if (anon_limiter.allow(getRTCClock()->getCurrentTime())) {
    if (data_len < 1) return 0;
    reply_path_len = *data++;
    data_len--;
    /* data is anon-req-supplied; bound copy with remaining data_len.
     * If the claimed path is longer than the bytes provided, copyPath
     * rejects (returns 0) and leaves reply_path stale — fall back to a
     * flood reply instead of emitting a corrupt direct path (F2).
     * path_len == 0 is a valid zero-hop direct reply, so don't treat
     * its (also-0) return as a rejection. */
    if (reply_path_len != 0 &&
        mesh::Packet::copyPath(reply_path, data, data_len, reply_path_len) == 0) {
      reply_path_len = OUT_PATH_UNKNOWN;
    }

    memcpy(reply_data, &sender_timestamp, 4);
    uint32_t now = getRTCClock()->getCurrentTime();
    memcpy(&reply_data[4], &now, 4);
    sprintf((char*)&reply_data[8], "%s\n%s", _prefs.node_name, _prefs.owner_info);

    return 8 + strlen((char*)&reply_data[8]);
  }
  return 0;
}

// ZEPHCORE: ours. Reply path bounded by the bytes actually received.
uint8_t RepeaterMesh::handleAnonClockReq(const mesh::Identity& sender, uint32_t sender_timestamp, const uint8_t* data, size_t data_len) {
  if (anon_limiter.allow(getRTCClock()->getCurrentTime())) {
    if (data_len < 1) return 0;
    reply_path_len = *data++;
    data_len--;
    /* data is anon-req-supplied; bound copy with remaining data_len.
     * If the claimed path is longer than the bytes provided, copyPath
     * rejects (returns 0) and leaves reply_path stale — fall back to a
     * flood reply instead of emitting a corrupt direct path (F2).
     * path_len == 0 is a valid zero-hop direct reply, so don't treat
     * its (also-0) return as a rejection. */
    if (reply_path_len != 0 &&
        mesh::Packet::copyPath(reply_path, data, data_len, reply_path_len) == 0) {
      reply_path_len = OUT_PATH_UNKNOWN;
    }

    memcpy(reply_data, &sender_timestamp, 4);
    uint32_t now = getRTCClock()->getCurrentTime();
    memcpy(&reply_data[4], &now, 4);
    reply_data[8] = 0;  // features
    if (repeatOff()) {  // ZEPHCORE
      reply_data[8] |= 0x80;
    }
    return 9;
  }
  return 0;
}

// ZEPHCORE: ours. ZephCore telemetry, stats and ACL paging; the reply is cut to
// max_len (maxReplyLen()), where upstream loses a longer one.
int RepeaterMesh::handleRequest(ClientInfo* sender, uint32_t sender_timestamp, uint8_t* payload, size_t payload_len, size_t max_len) {
  memcpy(reply_data, &sender_timestamp, 4);

  if (payload[0] == REQ_TYPE_GET_STATUS) {
    auto& radio_driver = getRadioDriver(_radio);
    RepeaterStats stats;
    stats.batt_milli_volts = _board.getBattMilliVolts();
    stats.curr_tx_queue_len = _mgr->getOutboundTotal();
    stats.noise_floor = (int16_t)_radio->getNoiseFloor();
    stats.last_rssi = (int16_t)radio_driver.getLastRSSI();
    stats.n_packets_recv = radio_driver.getPacketsRecv();
    stats.n_packets_sent = radio_driver.getPacketsSent();
    stats.total_air_time_secs = getTotalAirTime() / 1000;
    stats.total_up_time_secs = uptime_millis / 1000;
    stats.n_sent_flood = getNumSentFlood();
    stats.n_sent_direct = getNumSentDirect();
    stats.n_recv_flood = getNumRecvFlood();
    stats.n_recv_direct = getNumRecvDirect();
    stats.err_events = _err_flags;
    stats.last_snr = (int16_t)(radio_driver.getLastSNR() * 4);
    stats.n_direct_dups = MIN(((SimpleMeshTables *)getTables())->getNumDirectDups(), 0xFFFFu);  /* saturate, as upstream 26e43890 */
    stats.n_flood_dups = MIN(((SimpleMeshTables *)getTables())->getNumFloodDups(), 0xFFFFu);
    stats.total_rx_air_time_secs = getReceiveAirTime() / 1000;
    stats.n_recv_errors = radio_driver.getPacketsRecvErrors();
    memcpy(&reply_data[4], &stats, sizeof(stats));
    return 4 + sizeof(stats);
  }

  if (payload[0] == REQ_TYPE_GET_TELEMETRY_DATA) {
    uint8_t perm_mask = ~(payload[1]); // NEW: first reserved byte (of 4), is now inverse mask to apply to permissions

    telemetry.reset(max_len - 4);
    telemetry.addVoltage(TELEM_CHANNEL_SELF, (float)_board.getBattMilliVolts() / 1000.0f);

    // query other sensors -- target specific
    if ((sender->permissions & PERM_ACL_ROLE_MASK) == PERM_ACL_GUEST) {
      perm_mask = 0x00;  // just base telemetry allowed
    }
    sensors.querySensors(perm_mask, telemetry);

    // This default temperature will be overridden by external sensors (if any)
    float temperature = _board.getMCUTemperature();
    if(!isnan(temperature)) { // Supported boards with built-in temperature sensor. ESP32-C3 may return NAN
      telemetry.addTemperature(TELEM_CHANNEL_SELF, temperature); // Built-in MCU Temperature
    }

    // ZEPHCORE: wake the GPS (or extend its acquire window) so the next poll
    // has a fresher fix. A server's GPS is normally asleep between its 48 h
    // time syncs. Gated like the position, so a guest cannot keep it awake.
    if ((perm_mask & TELEM_PERM_LOCATION) && gps_is_enabled()) {
      gps_request_fresh_fix();
    }

    uint8_t tlen = telemetry.getSize();
    memcpy(&reply_data[4], telemetry.getBuffer(), tlen);
    return 4 + tlen; // reply_len
  }

  if (payload[0] == REQ_TYPE_GET_ACCESS_LIST && sender->isAdmin()) {
    uint8_t res1 = payload[1];
    uint8_t res2 = payload[2];
    if (res1 == 0 && res2 == 0) {
      uint8_t ofs = 4;
      for (int i = 0; i < acl.getNumClients() && (size_t)(ofs + 7) <= max_len; i++) {
        auto c = acl.getClientByIdx(i);
        if (c->permissions == 0) continue;
        memcpy(&reply_data[ofs], c->id.pub_key, 6);
        ofs += 6;
        reply_data[ofs++] = c->permissions;
      }
      return ofs;
    }
  }

  if (payload[0] == REQ_TYPE_GET_NEIGHBOURS) {
#if MAX_NEIGHBOURS > 0
    uint8_t request_version = payload[1];
    if (request_version == 0) {
      int reply_offset = 4;
      uint8_t count = payload[2];
      uint16_t offset;
      memcpy(&offset, &payload[3], 2);
      uint8_t order_by = payload[5];
      uint8_t pubkey_prefix_length = payload[6];

      if (pubkey_prefix_length > PUB_KEY_SIZE) {
        pubkey_prefix_length = PUB_KEY_SIZE;
      }

      // Create sorted copy
      int16_t neighbours_count = 0;
      NeighbourInfo* sorted_neighbours[MAX_NEIGHBOURS];
      for (int i = 0; i < MAX_NEIGHBOURS; i++) {
        if (neighbours[i].heard_timestamp > 0) {
          sorted_neighbours[neighbours_count++] = &neighbours[i];
        }
      }

      // Sort
      if (order_by == 0) {
        simple_sort(sorted_neighbours, (int)neighbours_count,
            [](const NeighbourInfo* a, const NeighbourInfo* b) {
          return a->heard_timestamp > b->heard_timestamp;
            });
      } else if (order_by == 1) {
        simple_sort(sorted_neighbours, (int)neighbours_count,
            [](const NeighbourInfo* a, const NeighbourInfo* b) {
          return a->heard_timestamp < b->heard_timestamp;
            });
      } else if (order_by == 2) {
        simple_sort(sorted_neighbours, (int)neighbours_count,
            [](const NeighbourInfo* a, const NeighbourInfo* b) {
          return a->snr > b->snr;
            });
      } else if (order_by == 3) {
        simple_sort(sorted_neighbours, (int)neighbours_count,
            [](const NeighbourInfo* a, const NeighbourInfo* b) {
          return a->snr < b->snr;
            });
      }

      // Build results
      int results_count = 0;
      int results_offset = 0;
      uint8_t results_buffer[130];
      int results_max = MIN((int)sizeof(results_buffer), (int)max_len - 8);
      for (int index = 0; index < count && index + offset < neighbours_count; index++) {
        int entry_size = pubkey_prefix_length + 4 + 1;
        if (results_offset + entry_size > results_max) break;

        auto neighbour = sorted_neighbours[index + offset];
        uint32_t heard_seconds_ago = getRTCClock()->getCurrentTime() - neighbour->heard_timestamp;
        memcpy(&results_buffer[results_offset], neighbour->id.pub_key, pubkey_prefix_length);
        results_offset += pubkey_prefix_length;
        memcpy(&results_buffer[results_offset], &heard_seconds_ago, 4);
        results_offset += 4;
        memcpy(&results_buffer[results_offset], &neighbour->snr, 1);
        results_offset += 1;
        results_count++;
      }

      memcpy(&reply_data[reply_offset], &neighbours_count, 2);
      reply_offset += 2;
      memcpy(&reply_data[reply_offset], &results_count, 2);
      reply_offset += 2;
      memcpy(&reply_data[reply_offset], results_buffer, results_offset);
      reply_offset += results_offset;

      return reply_offset;
    }
#endif
  }

  if (payload[0] == REQ_TYPE_GET_OWNER_INFO) {
    sprintf((char*)&reply_data[4], "%s\n%s\n%s", FIRMWARE_VERSION, _prefs.node_name, _prefs.owner_info);
    return 4 + StrHelper::utf8CutLen((char*)&reply_data[4], max_len - 4);
  }

  return 0;
}

mesh::Packet *RepeaterMesh::createSelfAdvert() {
  uint8_t app_data[MAX_ADVERT_DATA_SIZE];
  uint8_t app_data_len = _cli.buildAdvertData(ADV_TYPE_REPEATER, app_data);

  return createAdvert(self_id, app_data, app_data_len);
}

// ZEPHCORE: no openAppend() here: no log file on flash

static uint8_t max_loop_minimal[] =  { 0, /* 1-byte */  4, /* 2-byte */  2, /* 3-byte */  1 };
static uint8_t max_loop_moderate[] = { 0, /* 1-byte */  2, /* 2-byte */  1, /* 3-byte */  1 };
static uint8_t max_loop_strict[] =   { 0, /* 1-byte */  1, /* 2-byte */  1, /* 3-byte */  1 };

bool RepeaterMesh::isLooped(const mesh::Packet* packet, const uint8_t max_counters[]) {
  uint8_t hash_size = packet->getPathHashSize();
  uint8_t hash_count = packet->getPathHashCount();
  uint8_t n = 0;
  const uint8_t* path = packet->path;
  while (hash_count > 0) {      // count how many times this node is already in the path
    if (self_id.isHashMatch(path, hash_size)) n++;
    hash_count--;
    path += hash_size;
  }
  return n >= max_counters[hash_size];
}

// ZEPHCORE: ours. An explicit unscoped-flood flag instead of isWildcard() (UPSTREAM_TRACKER fad11c90).
void RepeaterMesh::sendFloodReply(mesh::Packet* packet, unsigned long delay_millis, uint8_t path_hash_size) {
  TransportKey req_scope;
  bool req_scope_known = recv_pkt_region != nullptr && !recv_pkt_region->isWildcard()
            && region_map.getTransportKeysFor(*recv_pkt_region, &req_scope, 1) > 0;

  switch (mesh::chooseReplyScope(req_scope_known, recv_pkt_unscoped_flood, !default_scope.isNull())) {
  case mesh::REPLY_SCOPE_REQUEST:
    sendFloodScoped(req_scope, packet, delay_millis, path_hash_size);  // same scope as the request
    break;
  case mesh::REPLY_SCOPE_DEFAULT:
    // requester's scope is unknown: a DIRECT request (no transport codes), or a
    // code that matched no Region. Un-scoped would be dropped at hop 0 by every
    // repeater running flood.max.unscoped=0.
    sendFloodScoped(default_scope, packet, delay_millis, path_hash_size);
    break;
  case mesh::REPLY_SCOPE_NONE:
    sendFlood(packet, delay_millis, path_hash_size);  // send un-scoped
    break;
  }
}

bool RepeaterMesh::allowPacketForward(const mesh::Packet *packet) {
  if (repeatOff()) return false;  // ZEPHCORE
  if (packet->isRouteFlood()
      && mesh::isFloodHopLimitExceeded(packet, _prefs.flood_max, _prefs.flood_max_unscoped, _prefs.flood_max_advert)) {
    return false;
  }
  if (packet->isRouteFlood() && recv_pkt_region == NULL) {
    MESH_DEBUG_PRINTLN("allowPacketForward: unknown transport code, or wildcard not allowed for FLOOD packet");
    return false;
  }
  if (packet->isRouteFlood() && _prefs.loop_detect != LOOP_DETECT_OFF) {
    const uint8_t* maximums;
    if (_prefs.loop_detect == LOOP_DETECT_MINIMAL) {
      maximums = max_loop_minimal;
    } else if (_prefs.loop_detect == LOOP_DETECT_MODERATE) {
      maximums = max_loop_moderate;
    } else {
      maximums = max_loop_strict;
    }
    if (isLooped(packet, maximums)) {
      MESH_DEBUG_PRINTLN("allowPacketForward: FLOOD packet loop detected!");
      return false;
    }
  }
  // ZEPHCORE: the twin guard, the role's own rules, then the dead-pair filter,
  // once per distinct packet. A packet refused here leaves no record.
  uint32_t now = (uint32_t)_ms->getMillis();
  if (packet->isRouteFlood() && _prefs.twin_guard) {
    int bits = _shared.twins.twinBits(packet, now);
    if (bits > 0) {
      _shared.twins_refused++;
      packet_log_twin(packet, bits);
      return false;
    }
  }
  if (!roleAllowsForward(packet)) return false;
  if (packet->isRouteFlood()) {
    bool refused = _filter.onRequest(packet, filterNow(), _prefs.fwd_filter, self_id.pub_key[0], _prefs.fwd_sweep);
    packetLogRequest(packet, refused);
    if (refused) return false;
  }
  if (packet->isRouteFlood() && _prefs.twin_guard) {
    _shared.twins.noteForward(packet, pathHasSelf(packet), now);
  }
  return true;
}

// ZEPHCORE: ours. True if this node's hash is anywhere in the packet's path.
bool RepeaterMesh::pathHasSelf(const mesh::Packet* packet) {
  uint8_t hash_size = packet->getPathHashSize();
  const uint8_t* path = packet->path;
  for (uint8_t n = packet->getPathHashCount(); n > 0; n--, path += hash_size) {
    if (self_id.isHashMatch(path, hash_size)) return true;
  }
  return false;
}

// ZEPHCORE: ours. Counts every flood copy for the twin guard, before the seen
// table; refuses nothing.
bool RepeaterMesh::filterRecvFloodPacket(mesh::Packet* packet) {
  if (_prefs.twin_guard) {
    _shared.twins.noteReception(packet, pathHasSelf(packet), (uint32_t)_ms->getMillis());
  }
  return false;
}

// ZEPHCORE: ours. The dead-pair table in /lfs/repeater/filter, streamed record
// by record. A file that is not a valid table is rewritten empty, once.
static bool filter_get(uint8_t* buf, size_t len, void* ctx) {
  ssize_t n = fs_read((struct fs_file_t*)ctx, buf, len);
  return n == (ssize_t)len;
}
static bool filter_put(const uint8_t* buf, size_t len, void* ctx) {
  ssize_t n = fs_write((struct fs_file_t*)ctx, buf, len);
  return n == (ssize_t)len;
}
struct FilterSaveCtx {
  const FwdFilter* filter;
  uint16_t now;
};
static bool filter_writer(struct fs_file_t* file, void* ctx) {
  const FilterSaveCtx* c = (const FilterSaveCtx*)ctx;
  return c->filter->save(filter_put, file, c->now);
}

uint16_t RepeaterMesh::filterNow() {
  return (uint16_t)(k_uptime_get() / 60000);
}

void RepeaterMesh::loadFilter() {
  char path[48];
  snprintf(path, sizeof(path), "%s/filter", _store->getBasePath());
  struct fs_dirent entry;
  if (fs_stat(path, &entry) < 0) return;  // no file: written at the first save

  struct fs_file_t file;
  fs_file_t_init(&file);
  bool ok = false;
  if (fs_open(&file, path, FS_O_READ) == 0) {
    ok = _filter.load(filter_get, &file, entry.size, filterNow());
    fs_close(&file);
  }
  if (!ok) {
    LOG_INF("filter: stored table not usable, cleared");
    _filter.clear();
    saveFilter();
  }
}

void RepeaterMesh::saveFilter() {
  char path[48];
  snprintf(path, sizeof(path), "%s/filter", _store->getBasePath());
  FilterSaveCtx ctx = {&_filter, filterNow()};
  if (zephcore_fs_atomic_write(path, filter_writer, &ctx, "filter")) {
    _filter.markSaved();
  }
  _filter_save_at = 0;
  _filter_routine_at = futureMillis(FILTER_SAVE_MS);
}

// ZEPHCORE: ours. Hourly timeout and rate decay; a pair that died or revived
// is saved within FILTER_SAVE_SOON_MS, other changes at the first hourly tick
// FILTER_SAVE_MS after the last save.
void RepeaterMesh::filterTick() {
  if (millisHasNowPassed(_filter_tick_at)) {
    _filter.hourly(filterNow());
    _filter_tick_at = futureMillis(FILTER_TICK_MS);
    if (_filter.dirty() && millisHasNowPassed(_filter_routine_at)) saveFilter();
    filterLogTable();
  }
  if (_filter.urgent() && !_filter_save_at) {
    _filter_save_at = futureMillis(FILTER_SAVE_SOON_MS);
  }
  if (_filter_save_at && millisHasNowPassed(_filter_save_at)) {
    saveFilter();
  }
  filterLogTableStep();
}

#if IS_ENABLED(CONFIG_ZEPHCORE_PACKET_LOGGING)
/* `FLT` console lines for diagnostics (diagpush): one per filter event, and after
 * each hourly tick a summary line, then the whole table FILTER_DUMP_LINES lines per
 * FILTER_DUMP_GAP_MS so the console's TX buffer never overflows. Ages are minutes. */
static void filter_log_slot(const char* ev, const FwdFilter::Slot& s, uint16_t now) {
  char pair[16];
  FwdFilter::formatPair(pair, sizeof(pair), s);
  zc_console_line_start();
  printk("FLT t=%u ev=%s pair=%s dead=%d streak=%u rate=%u refused=%u heard=%u fwd=%u\n", k_uptime_get_32(), ev,
         pair, (s.flags & FwdFilter::F_DEAD) ? 1 : 0, (unsigned)s.streak, (unsigned)s.rate, (unsigned)s.refused,
         (unsigned)(uint16_t)(now - s.t_use), (unsigned)(uint16_t)(now - s.t_fwd));
}
static void filter_log_event(FwdFilter::Event ev, const FwdFilter::Slot& s, uint16_t now, void*) {
  filter_log_slot(FwdFilter::eventName(ev), s, now);
}
#endif

void RepeaterMesh::filterLogTable() {
#if IS_ENABLED(CONFIG_ZEPHCORE_PACKET_LOGGING)
  zc_console_line_start();
  printk("FLT t=%u ev=sum on=%u pairs=%d dead=%d refused_req=%u refused_anon=%u probes=%u timed_out=%u "
         "sweep=%u sweepers=%d refused_sweep=%u\n",
         k_uptime_get_32(), (unsigned)_prefs.fwd_filter, _filter.numUsed(), _filter.numDead(),
         (unsigned)_filter.refusedReq(), (unsigned)_filter.refusedAnon(), (unsigned)_filter.probes(),
         (unsigned)_filter.timedOut(), (unsigned)_prefs.fwd_sweep, _filter.numSweepers(filterNow()),
         (unsigned)_filter.refusedSweep());
  _filter_dump_slot = 0;
  _filter_dump_at = futureMillis(0);
#endif
}

// ZEPHCORE: the next lines of a table dump started by filterLogTable(), when due.
void RepeaterMesh::filterLogTableStep() {
#if IS_ENABLED(CONFIG_ZEPHCORE_PACKET_LOGGING)
  if (_filter_dump_slot < 0 || !millisHasNowPassed(_filter_dump_at)) return;
  uint16_t now = filterNow();
  int lines = 0;
  while (_filter_dump_slot < FwdFilter::SLOTS && lines < FILTER_DUMP_LINES) {
    const FwdFilter::Slot& s = _filter.slot(_filter_dump_slot++);
    if (s.flags & FwdFilter::F_USED) {
      filter_log_slot("tab", s, now);
      lines++;
    }
  }
  if (_filter_dump_slot >= FwdFilter::SLOTS) {
    _filter_dump_slot = -1;
  } else {
    _filter_dump_at = futureMillis(FILTER_DUMP_GAP_MS);
  }
#endif
}

// ZEPHCORE: packet-logging builds: a `DEAD` line per refusal and an `FLT ev=req`
// line per tracked request, with the packet hash and the verdict.
void RepeaterMesh::packetLogRequest(const mesh::Packet* packet, bool refused) {
#if IS_ENABLED(CONFIG_ZEPHCORE_PACKET_LOGGING)
  const FwdFilter::Slot* s = _filter.lastSlot();
  if (!s) return;
  char pair[16];
  FwdFilter::formatPair(pair, sizeof(pair), *s);
  if (refused) packet_log_dead(packet, pair);
  uint8_t hash[MAX_HASH_SIZE];
  char hex[MAX_HASH_SIZE * 2 + 1];
  packet->calculatePacketHash(hash);
  mesh::Utils::toHex(hex, hash, MAX_HASH_SIZE);
  const char* verdict = _filter.lastSwept() ? "sweep"
                        : refused ? "refuse"
                        : ((s->flags & FwdFilter::F_DEAD) && _prefs.fwd_filter) ? "probe" : "fwd";
  zc_console_line_start();
  printk("FLT t=%u ev=req hash=%s pair=%s type=%d hops=%u verdict=%s on=%u dead=%d streak=%u rate=%u\n",
         k_uptime_get_32(), hex, pair, packet->getPayloadType(), (unsigned)packet->getPathHashCount(), verdict,
         (unsigned)_prefs.fwd_filter, (s->flags & FwdFilter::F_DEAD) ? 1 : 0, (unsigned)s->streak,
         (unsigned)s->rate);
#else
  (void)packet;
  (void)refused;
#endif
}

// ZEPHCORE: ours. Zephyr clock formatting.
const char* RepeaterMesh::getLogDateTime() {
  static char tmp[48];
  uint32_t now = getRTCClock()->getCurrentTime();
  /* Match Arduino format: "HH:MM:SS - D/M/YYYY U" */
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

// ZEPHCORE: ours. Packet logging through helpers/PacketLog.h.
void RepeaterMesh::logRxRaw(float snr, float rssi, const uint8_t raw[], int len) {
#if IS_ENABLED(CONFIG_ZEPHCORE_PACKET_LOGGING)
  /* Arduino-compatible RAW packet hex dump */
  static char hex_buf[MAX_TRANS_UNIT * 2 + 1];
  mesh::Utils::toHex(hex_buf, raw, len);
  zc_console_line_start();
  printk("%s RAW: %s\n", getLogDateTime(), hex_buf);
#endif
  (void)snr;
  (void)rssi;
#if IS_ENABLED(CONFIG_ZEPHCORE_REPEATER_UPLINK) && IS_ENABLED(CONFIG_MQTT_LIB)
  _uplink_last_rssi = rssi;
  _uplink_last_raw_len = len <= (int)sizeof(_uplink_last_raw) ? len : (int)sizeof(_uplink_last_raw);
  if (_uplink_last_raw_len > 0) {
    memcpy(_uplink_last_raw, raw, _uplink_last_raw_len);
  }
#endif
}

// ZEPHCORE: ours. Packet logging through helpers/PacketLog.h.
void RepeaterMesh::logRx(mesh::Packet* pkt, int len, float score) {
  packet_log_rx(getLogDateTime(), pkt, _radio->getLastRSSI(), score, _radio->getEstAirtimeFor(len));
  if (_logging) {
    LOG_INF("RX len=%d type=%d route=%s payload_len=%d SNR=%d RSSI=%d",
      len, pkt->getPayloadType(), pkt->isRouteDirect() ? "D" : "F",
      pkt->payload_len, (int)_radio->getLastSNR(), (int)_radio->getLastRSSI());
  }
#if IS_ENABLED(CONFIG_ZEPHCORE_REPEATER_UPLINK) && IS_ENABLED(CONFIG_MQTT_LIB)
  _uplink_last_score = score;
  publishUplinkPacket(pkt);
#endif
}

// ZEPHCORE: ours. Packet logging through helpers/PacketLog.h.
void RepeaterMesh::logTx(mesh::Packet* pkt, int len) {
  packet_log_tx(getLogDateTime(), pkt);
  if (_logging) {
    LOG_INF("TX len=%d type=%d route=%s payload_len=%d",
      len, pkt->getPayloadType(), pkt->isRouteDirect() ? "D" : "F",
      pkt->payload_len);
  }
}

// ZEPHCORE: ours. Packet logging through helpers/PacketLog.h.
void RepeaterMesh::logTxFail(mesh::Packet* pkt, int len) {
  if (_logging) {
    LOG_WRN("TX FAIL len=%d type=%d route=%s payload_len=%d",
      len, pkt->getPayloadType(), pkt->isRouteDirect() ? "D" : "F",
      pkt->payload_len);
  }
}

// ZEPHCORE: ours. LBT diagnostic lines (CONFIG_ZEPHCORE_LBT_LOGGING), helpers/PacketLog.h.
void RepeaterMesh::logTxAttempt(const mesh::Packet* pkt, const char* outcome, uint32_t retry_ms) {
  packet_log_lbt(outcome, pkt, getLbtRefusals(), retry_ms, _radio->getNoiseFloor(), _mgr);
}

// ZEPHCORE: no calcRxDelay() here: rx delay is replaced by the adaptive contention window

// ZEPHCORE: ours. Flood and direct forwards: one LBT slot draw (LLD 02 §21).
uint32_t RepeaterMesh::getRetransmitDelay(const mesh::Packet* packet) {
  (void)packet;
  return computeForwardDelay();
}
uint32_t RepeaterMesh::getDirectRetransmitDelay(const mesh::Packet* packet) {
  (void)packet;
  return computeForwardDelay();
}

// ZEPHCORE: ours. Also records whether the packet was an unscoped flood; a
// transport flood with code 0 is one, wildcard deny included (UPSTREAM_TRACKER 01f9293b).
mesh::DispatcherAction RepeaterMesh::onRecvPacket(mesh::Packet* pkt) {
  // Determine the request packet's region so sendFloodReply() can echo the same
  // scope. Runs for every packet (not just floods) so recv_pkt_region is cleared
  // for direct packets instead of inheriting the last flood's region.
  recv_pkt_unscoped_flood = mesh::isUnscopedFlood(pkt);
  if (recv_pkt_unscoped_flood) {
    if (region_map.getWildcard().flags & REGION_DENY_FLOOD) {
      recv_pkt_region = nullptr;
    } else {
      recv_pkt_region = &region_map.getWildcard();
    }
  } else if (pkt->getRouteType() == ROUTE_TYPE_TRANSPORT_FLOOD) {
    recv_pkt_region = region_map.findMatch(pkt, REGION_DENY_FLOOD);
  } else {
    recv_pkt_region = nullptr;
  }
  _filter.noteReply(pkt, filterNow());  // ZEPHCORE: before dedup, flood or direct
  return Mesh::onRecvPacket(pkt);
}

// ZEPHCORE: ours. Bounded request parsing.
void RepeaterMesh::onAnonDataRecv(mesh::Packet* packet, const uint8_t* secret, const mesh::Identity& sender, uint8_t* data, size_t len) {
  if (packet->getPayloadType() == PAYLOAD_TYPE_ANON_REQ) {
    uint32_t timestamp;
    memcpy(&timestamp, data, 4);

    data[len] = 0;
    uint8_t reply_len;

    reply_path_len = OUT_PATH_UNKNOWN;
    if (data[4] == 0 || data[4] >= ' ') {
      // A password is text, then zero padding; anything else is dropped before it
      // can move the client's timestamp (LLD 07 section 28).
      if (!StrHelper::isTextThenPadding(&data[4], len - 4)) {
        MESH_DEBUG_PRINTLN("onAnonDataRecv: password is not text plus padding");
        return;
      }
      reply_len = handleLoginReq(sender, secret, timestamp, &data[4], packet->isRouteFlood());
    } else if (data[4] == ANON_REQ_TYPE_REGIONS && packet->isRouteDirect()) {
      reply_len = handleAnonRegionsReq(sender, timestamp, &data[5], (len > 5) ? (len - 5) : 0);
    } else if (data[4] == ANON_REQ_TYPE_OWNER && packet->isRouteDirect()) {
      reply_len = handleAnonOwnerReq(sender, timestamp, &data[5], (len > 5) ? (len - 5) : 0);
    } else if (data[4] == ANON_REQ_TYPE_BASIC && packet->isRouteDirect()) {
      reply_len = handleAnonClockReq(sender, timestamp, &data[5], (len > 5) ? (len - 5) : 0);
    } else {
      reply_len = 0;
    }

    if (reply_len == 0) return;

    /* A DIRECT request that supplied no reply path can still be answered
     * along the out_path already stored for this client, as
     * onPeerDataRecv() does for REQ. Flooding it instead is both wasteful
     * and — under flood.max.unscoped=0 — silently undeliverable. */
    ClientInfo* client = acl.getClient(sender.pub_key, PUB_KEY_SIZE);
    bool have_out_path = client != nullptr && client->out_path_len != OUT_PATH_UNKNOWN
        && client->side == _side;  // ZEPHCORE: learned on this side

    switch (mesh::chooseReplyRoute(packet->isRouteFlood(),
                 reply_path_len != OUT_PATH_UNKNOWN, have_out_path)) {
    case mesh::REPLY_ROUTE_PATH_RETURN: {
      // let this sender know the path TO here, so they can use sendDirect() later
      mesh::Packet* path = createPathReturn(sender, secret, packet->path, packet->path_len,
                    PAYLOAD_TYPE_RESPONSE, reply_data, reply_len);
      if (path) sendFloodReply(path, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
      break;
    }
    case mesh::REPLY_ROUTE_DIRECT_SUPPLIED: {
      mesh::Packet* reply = createDatagram(PAYLOAD_TYPE_RESPONSE, sender, secret, reply_data, reply_len);
      if (reply) sendDirect(reply, reply_path, reply_path_len, SERVER_RESPONSE_DELAY);
      break;
    }
    case mesh::REPLY_ROUTE_DIRECT_OUT_PATH: {
      mesh::Packet* reply = createDatagram(PAYLOAD_TYPE_RESPONSE, sender, secret, reply_data, reply_len);
      if (reply) sendDirect(reply, client->out_path, client->out_path_len, SERVER_RESPONSE_DELAY);
      break;
    }
    case mesh::REPLY_ROUTE_FLOOD: {
      mesh::Packet* reply = createDatagram(PAYLOAD_TYPE_RESPONSE, sender, secret, reply_data, reply_len);
      if (reply) sendFloodReply(reply, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
      break;
    }
    }
  }
}

int RepeaterMesh::searchPeersByHash(const uint8_t *hash) {
  int n = 0;
  for (int i = 0; i < acl.getNumClients(); i++) {
    if (acl.getClientByIdx(i)->id.isHashMatch(hash)) {
      matching_peer_indexes[n++] = i; // store the INDEXES of matching contacts (for subsequent 'peer' methods)
    }
  }
  return n;
}

void RepeaterMesh::getPeerSharedSecret(uint8_t *dest_secret, int peer_idx) {
  int i = matching_peer_indexes[peer_idx];
  if (i >= 0 && i < acl.getNumClients()) {
    // lookup pre-calculated shared_secret
    memcpy(dest_secret, acl.getClientByIdx(i)->shared_secret, PUB_KEY_SIZE);
  } else {
    MESH_DEBUG_PRINTLN("getPeerSharedSecret: Invalid peer idx: %d", i);
  }
}

static bool isShare(const mesh::Packet *packet) {
  if (packet->hasTransportCodes()) {
    return packet->transport_codes[0] == 0 && packet->transport_codes[1] == 0;  // codes { 0, 0 } means 'send to nowhere'
  }
  return false;
}

// ZEPHCORE: ours. Feeds the mesh time sync.
void RepeaterMesh::onAdvertRecv(mesh::Packet* packet, const mesh::Identity& id, uint32_t timestamp,
        const uint8_t* app_data, size_t app_data_len) {
  mesh::Mesh::onAdvertRecv(packet, id, timestamp, app_data, app_data_len);

  /* Signature already verified by mesh::Mesh before this hook fires.
   * Skip share rebroadcasts — they replay stale stored adverts and would
   * churn the original sender's tenure. */
  if (!isShare(packet)) {
    _timesync.onAdvertHeard(id.pub_key, timestamp, packet->getPathHashCount(),
          (uint32_t)(k_uptime_get() / 1000));
  }

  if (packet->getPathHashCount() == 0 && !isShare(packet)) {
    AdvertDataParser parser(app_data, app_data_len);
    if (parser.isValid() && parser.getType() == ADV_TYPE_REPEATER) {
      putNeighbour(id, timestamp, packet->getSNR());
    }
  }
}

void RepeaterMesh::onPeerDataRecv(mesh::Packet *packet, uint8_t type, int sender_idx, const uint8_t *secret,
                            uint8_t *data, size_t len) {
  int i = matching_peer_indexes[sender_idx];
  if (i < 0 || i >= acl.getNumClients()) { // get from our known_clients table (sender SHOULD already be known in this context)
    MESH_DEBUG_PRINTLN("onPeerDataRecv: invalid peer idx: %d", i);
    return;
  }
  ClientInfo* client = acl.getClientByIdx(i);

  if (type == PAYLOAD_TYPE_REQ) { // request (from a Known admin client!)
    uint32_t timestamp;
    memcpy(&timestamp, data, 4);

    // ZEPHCORE: requests keep their own mark, so a request cannot lock out login
    // or CLI (LLD 07 section 28).
    if (timestamp > client->last_req_timestamp) { // prevent replay attacks
      noteClientSide(client);  // ZEPHCORE
      int reply_len = handleRequest(client, timestamp, &data[4], len - 4, mesh::maxReplyLen(packet));
      if (reply_len == 0) return; // invalid command

      client->last_req_timestamp = timestamp;
      client->last_activity = getRTCClock()->getCurrentTime();

      if (packet->isRouteFlood()) {
        // let this sender know path TO here, so they can use sendDirect(), and ALSO encode the response
        mesh::Packet *path = createPathReturn(client->id, secret, packet->path, packet->path_len,
                                              PAYLOAD_TYPE_RESPONSE, reply_data, reply_len);
        if (path) sendFloodReply(path, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
      } else {
        mesh::Packet *reply =
            createDatagram(PAYLOAD_TYPE_RESPONSE, client->id, secret, reply_data, reply_len);
        if (reply) {
          if (client->out_path_len != OUT_PATH_UNKNOWN) { // we have an out_path, so send DIRECT
            sendDirect(reply, client->out_path, client->out_path_len, SERVER_RESPONSE_DELAY);
          } else {
            sendFloodReply(reply, SERVER_RESPONSE_DELAY, packet->getPathHashSize());
          }
        }
      }
    } else {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: possible replay attack detected");
    }
  } else if (type == PAYLOAD_TYPE_TXT_MSG && len > 5 && client->isAdmin()) { // a CLI command
    uint32_t sender_timestamp;
    memcpy(&sender_timestamp, data, 4); // timestamp (by sender's RTC clock - which could be wrong)
    uint8_t flags = (data[4] >> 2);        // message attempt number, and other flags

    if (!(flags == TXT_TYPE_PLAIN || flags == TXT_TYPE_CLI_DATA || flags == TXT_TYPE_CLI_COMMAND)) {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: unsupported text type received: flags=%02x", (uint32_t)flags);
    } else if (!StrHelper::isTextThenPadding(&data[5], len - 5, flags == TXT_TYPE_PLAIN)) {
      // ZEPHCORE: a command is text, then zero padding (a plain text may carry its
      // attempt number and padding hint); anything else is dropped before it can move the client's
      // timestamp (LLD 07 section 28).
      MESH_DEBUG_PRINTLN("onPeerDataRecv: text is not text plus padding");
      _err_flags |= ERR_EVENT_DIAG1;   // report in next Get Stats
    } else if (_reply_echo.matches(data, 5 + strnlen((const char *)&data[5], len - 5))) {
      // ZEPHCORE: one of our own CLI replies coming back with the hash bytes swapped.
      MESH_DEBUG_PRINTLN("onPeerDataRecv: text is our own reply");
    } else if (sender_timestamp >= client->last_timestamp) { // prevent replay attacks
      bool is_retry = (sender_timestamp == client->last_timestamp);
      noteClientSide(client);  // ZEPHCORE
      client->last_timestamp = sender_timestamp;
      client->last_activity = getRTCClock()->getCurrentTime();

      // len can be > original length, but 'text' will be padded with zeroes
      data[len] = 0; // need to make a C string again, with null terminator

      if (flags == TXT_TYPE_PLAIN) { // for legacy CLI, send Acks
        uint32_t ack_hash; // calc truncated hash of the message timestamp + text + sender pub_key, to prove
                           // to sender that we got it
        mesh::Utils::sha256((uint8_t *)&ack_hash, 4, data, 5 + strlen((char *)&data[5]), client->id.pub_key,
                            PUB_KEY_SIZE);

        mesh::Packet *ack = createAck(ack_hash);
        if (ack) {
          if (client->out_path_len == OUT_PATH_UNKNOWN) {
            sendFloodReply(ack, TXT_ACK_DELAY, packet->getPathHashSize());
          } else {
            sendDirect(ack, client->out_path, client->out_path_len, TXT_ACK_DELAY);
          }
        }
      }

      uint8_t temp[166];
      char *command = (char *)&data[5];
      char *reply = (char *)&temp[5];
      if (is_retry) {
        *reply = 0;
      } else {
        handleCommand(sender_timestamp, command, reply);
      }
      int text_len = strlen(reply);
      if (text_len > 0) {
        uint32_t timestamp = getRTCClock()->getCurrentTimeUnique();
        if (timestamp == sender_timestamp) {
          // WORKAROUND: the two timestamps need to be different, in the CLI view
          timestamp++;
        }
        memcpy(temp, &timestamp, 4);        // mostly an extra blob to help make packet_hash unique
        temp[4] = (TXT_TYPE_CLI_DATA << 2); // NOTE: legacy was: TXT_TYPE_PLAIN
        _reply_echo.note(temp, 5 + text_len);

        auto reply = createDatagram(PAYLOAD_TYPE_TXT_MSG, client->id, secret, temp, 5 + text_len);
        if (reply) {
          if (client->out_path_len == OUT_PATH_UNKNOWN) {
            sendFloodReply(reply, CLI_REPLY_DELAY_MILLIS, packet->getPathHashSize());
          } else {
            sendDirect(reply, client->out_path, client->out_path_len, CLI_REPLY_DELAY_MILLIS);
          }
        }
      }
    } else {
      MESH_DEBUG_PRINTLN("onPeerDataRecv: possible replay attack detected");
    }
  }
}

bool RepeaterMesh::onPeerPathRecv(mesh::Packet *packet, int sender_idx, const uint8_t *secret, uint8_t *path,
                            uint8_t path_len, uint8_t extra_type, uint8_t *extra, uint8_t extra_len) {
  // TODO: prevent replay attacks
  int i = matching_peer_indexes[sender_idx];

  if (i >= 0 && i < acl.getNumClients()) { // get from our known_clients table (sender SHOULD already be known in this context)
    MESH_DEBUG_PRINTLN("PATH to client, path_len=%d", (uint32_t)path_len);
    auto client = acl.getClientByIdx(i);
    noteClientSide(client);  // ZEPHCORE: the path below is this side's

    // store a copy of path, for sendDirect()
    client->out_path_len = mesh::Packet::copyPath(client->out_path, path, path_len);
    client->last_activity = getRTCClock()->getCurrentTime();
  } else {
    MESH_DEBUG_PRINTLN("onPeerPathRecv: invalid peer idx: %d", i);
  }

  // NOTE: no reciprocal path send!!
  return false;
}

#define CTL_TYPE_NODE_DISCOVER_REQ   0x80
#define CTL_TYPE_NODE_DISCOVER_RESP  0x90

void RepeaterMesh::onControlDataRecv(mesh::Packet* packet) {
  uint8_t type = packet->payload[0] & 0xF0;    // just test upper 4 bits
  if (type == CTL_TYPE_NODE_DISCOVER_REQ && packet->payload_len >= 6
      && !repeatOff() && discover_limiter.allow(rtc_clock.getCurrentTime())
      && !isHiddenNode()   // this node wishes to NOT be discoverable
  ) {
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

    if ((filter & (1 << ADV_TYPE_REPEATER)) != 0 && _prefs.discovery_mod_timestamp >= since) {
      bool prefix_only = packet->payload[0] & 1;
      uint8_t data[6 + PUB_KEY_SIZE];
      data[0] = CTL_TYPE_NODE_DISCOVER_RESP | ADV_TYPE_REPEATER;   // low 4-bits for node type
      data[1] = packet->_snr;   // let sender know the inbound SNR ( x 4)
      memcpy(&data[2], &tag, 4);     // include tag from request, for client to match to
      memcpy(&data[6], self_id.pub_key, PUB_KEY_SIZE);
      auto resp = createControlData(data, prefix_only ? 6 + 8 : 6 + PUB_KEY_SIZE);
      if (resp) {
        // ZEPHCORE: every repeater in range answers at once: upstream's spread
        // (0-10 airtimes at txdelay 0.5), not the forward slot draw.
        uint32_t air = _radio->getEstAirtimeFor(resp->getRawLength());
        sendZeroHop(resp, 4 * getRNG()->nextInt(0, 5 * air / 2 + 1));  // apply random delay (widened x4), as multiple nodes can respond to this
      }
    }
  } else if (type == CTL_TYPE_NODE_DISCOVER_RESP && packet->payload_len >= 6) {
    uint8_t node_type = packet->payload[0] & 0x0F;
    if (node_type != ADV_TYPE_REPEATER) {
      return;
    }
    if (packet->payload_len < 6 + PUB_KEY_SIZE) {
      MESH_DEBUG_PRINTLN("onControlDataRecv: DISCOVER_RESP pubkey too short: %d", (uint32_t)packet->payload_len);
      return;
    }

    if (pending_discover_tag == 0 || millisHasNowPassed(pending_discover_until)) {
      pending_discover_tag = 0;
      return;
    }
    uint32_t tag;
    memcpy(&tag, &packet->payload[2], 4);
    if (tag != pending_discover_tag) {
      return;
    }

    mesh::Identity id(&packet->payload[6]);
    if (id.matches(self_id)) {
      return;
    }
    putNeighbour(id, rtc_clock.getCurrentTime(), packet->getSNR());
  }
}

void RepeaterMesh::sendNodeDiscoverReq() {
  uint8_t data[10];
  data[0] = CTL_TYPE_NODE_DISCOVER_REQ; // prefix_only=0
  data[1] = (1 << ADV_TYPE_REPEATER);
  getRNG()->random(&data[2], 4); // tag
  memcpy(&pending_discover_tag, &data[2], 4);
  pending_discover_until = futureMillis(60000);
  uint32_t since = 0;
  memcpy(&data[6], &since, 4);

  auto pkt = createControlData(data, sizeof(data));
  if (pkt) {
    sendZeroHop(pkt);
  }
}

// ZEPHCORE: ours. Zephyr datastore and ZephCore members.
RepeaterMesh::RepeaterMesh(mesh::MainBoard& board, mesh::Radio& radio, mesh::MillisecondClock& ms,
         mesh::RNG& rng, mesh::RTCClock& rtc, mesh::MeshTables& tables,
         RepeaterShared& shared, mesh::PacketManager& mgr)
  : mesh::Mesh(radio, ms, rng, rtc, mgr, tables),
    _board(board),
    _shared(shared), acl(shared.acl), key_store(shared.key_store), region_map(shared.region_map),
    _cli(board, rtc, sensors, &region_map, &acl, &_prefs, this),
    temp_map(key_store),
    discover_limiter(4, 120),
    anon_limiter(4, 180),
    login_fail_limiter(shared.login_fail_limiter),
    _filter(shared.filter),
    telemetry(MAX_PACKET_PAYLOAD - 4),
    _timesync(shared.timesync) {

  _store = nullptr;
  last_millis = 0;
  uptime_millis = 0;
  next_local_advert = next_flood_advert = 0;
  dirty_contacts_expiry = 0;
  set_radio_at = revert_radio_at = 0;
  _logging = false;
  region_load_active = false;
  recv_pkt_region = nullptr;
  recv_pkt_unscoped_flood = false;
  memset(default_scope.key, 0, sizeof(default_scope.key));
  pending_discover_tag = 0;
  pending_discover_until = 0;

#if MAX_NEIGHBOURS > 0
  neighbours = shared.neighbours;  // ZEPHCORE: cleared by RepeaterShared
#endif

  initNodePrefs(&_prefs);
  strcpy(_prefs.node_name, "Repeater");
  _prefs.advert_loc_policy = ADVERT_LOC_PREFS;  // Repeaters always advertise prefs coordinates
  _prefs.loop_detect = LOOP_DETECT_MODERATE;
  _prefs.gps_interval = CONFIG_ZEPHCORE_REPEATER_GPS_INTERVAL_SEC;  // ZEPHCORE: 48 h, a fix for time sync
  _prefs.gps_enabled = 1;      // ZEPHCORE: GPS on for time sync (upstream: 0)
  _prefs.gps_enabled_set = 1;
  /* path_hash_mode = 1 moved into initNodePrefs() -- it is the default for
   * every role, and a default listed only at one call site is invisible to
   * the others (the companion never got it). */
#if IS_ENABLED(CONFIG_ZEPHCORE_REPEATER_UPLINK) && IS_ENABLED(CONFIG_MQTT_LIB)
  memset(&_uplink_creds, 0, sizeof(_uplink_creds));
  observer_creds_init(&_uplink_creds);
  _uplink_reboot_required = false;
  memset(_uplink_pubkey_hex, 0, sizeof(_uplink_pubkey_hex));
  memset(_uplink_packets_topic, 0, sizeof(_uplink_packets_topic));
  memset(_uplink_status_topic, 0, sizeof(_uplink_status_topic));
  _uplink_last_score = 0.0f;
  _uplink_last_rssi = 0.0f;
  _uplink_last_raw_len = 0;
  _uplink_next_status_at = 0;
  atomic_set(&_uplink_connect_pending, 0);
#endif
}

// ZEPHCORE: ours. Zephyr storage and radio setup.
void RepeaterMesh::begin(RepeaterDataStore* store) {
  _store = store;

  /* Prefs and identity are loaded by the caller (main_repeater.cpp) before
   * begin() — the radio reads freq/bw/sf/cr through _prefs during
   * Mesh::begin() → Dispatcher::begin() → Radio::begin(). */
  mesh::Mesh::begin();
  /* last_timestamp is RAM only: every client starts at the boot clock less
   * REPLAY_BOOT_SLACK, so frames recorded before that do not run again after a
   * reboot (devdocs/lld/07-server-roles.md section 22). */
  {
    uint32_t now = getRTCClock()->getCurrentTime();
    _replay_floor = now > REPLAY_BOOT_SLACK ? now - REPLAY_BOOT_SLACK : 0;
  }
  if (_loads_shared) {  // ZEPHCORE: once per node, not per radio
    acl.load(_store->getFS(), self_id);
    for (int i = 0; i < acl.getNumClients(); i++) {
      acl.getClientByIdx(i)->last_timestamp = _replay_floor;
      acl.getClientByIdx(i)->last_req_timestamp = _replay_floor;
    }
    region_map.load(_store->getFS());
    _filter_routine_at = futureMillis(FILTER_SAVE_MS);  // ZEPHCORE
    loadFilter();
    _filter_tick_at = futureMillis(FILTER_TICK_MS);
#if IS_ENABLED(CONFIG_ZEPHCORE_PACKET_LOGGING)
    _filter.setEventHook(filter_log_event, nullptr);
#endif
    filterLogTable();
  }

  // establish default-scope from persisted default region (if any)
  {
    RegionEntry* r = region_map.getDefaultRegion();
    if (r) {
      region_map.getTransportKeysFor(*r, &default_scope, 1);
    }
  }

  updateAdvertTimer();
  updateFloodAdvertTimer();

  _board.setAdcMultiplier(_prefs.adc_multiplier);

  LOG_INF("RepeaterMesh started: %s (freq=%.2f bw=%.0f sf=%d cr=%d)",
    _prefs.node_name, (double)_prefs.freq, (double)_prefs.bw, _prefs.sf, _prefs.cr);
#if IS_ENABLED(CONFIG_ZEPHCORE_REPEATER_UPLINK) && IS_ENABLED(CONFIG_MQTT_LIB)
  observer_creds_load(&_uplink_creds, _store->getBasePath());
  mesh::Utils::toHex(_uplink_pubkey_hex, self_id.pub_key, PUB_KEY_SIZE);
  _uplink_pubkey_hex[PUB_KEY_SIZE * 2] = '\0';

  const char *iata = _uplink_creds.mqtt_iata[0] ? _uplink_creds.mqtt_iata : "XXX";
  snprintf(_uplink_packets_topic, sizeof(_uplink_packets_topic),
     "meshcore/%s/%s/packets", iata, _uplink_pubkey_hex);
  snprintf(_uplink_status_topic, sizeof(_uplink_status_topic),
     "meshcore/%s/%s/status", iata, _uplink_pubkey_hex);

  if (isUplinkEnabled() && _uplink_creds.wifi_ssid[0] && _uplink_creds.mqtt_host[0]) {
    s_uplink_mesh = this;
    zc_wifi_station_start(_uplink_creds.wifi_ssid, _uplink_creds.wifi_psk, uplink_time_sync_cb,
              true /* WiFi power save */);
    mqtt_publisher_start(&_uplink_creds, _prefs.node_name,
             _uplink_status_topic, _uplink_packets_topic);
    mqtt_publisher_set_connect_cb([]() {
        /* Runs on the MQTT publisher thread — DON'T publish here. It would
         * race the main-thread producer on the publisher's staging buffer
         * and toggle the battery-ADC regulator off-main. Defer to the main
         * loop via an atomic flag drained in maintenanceLoop(). */
        if (s_uplink_mesh) {
      atomic_set(&s_uplink_mesh->_uplink_connect_pending, 1);
      /* Wake the main loop so "online" publishes immediately.
       * Without this the flag waits for whatever deadline fires
       * next — up to UPLINK_STATUS_INTERVAL_MS (5 min) on an idle
       * repeater, since maintenance no longer ticks every 5 s. */
      s_uplink_mesh->notifyWake();
        }
    });
    _uplink_next_status_at = futureMillis(UPLINK_STATUS_INTERVAL_MS);
    LOG_INF("Repeater uplink active: %s", _uplink_packets_topic);
  } else {
    LOG_INF("Repeater uplink inactive");
  }
#endif
}

void RepeaterMesh::sendFloodScoped(const TransportKey& scope, mesh::Packet* pkt, uint32_t delay_millis, uint8_t path_hash_size) {
  if (scope.isNull()) {
    sendFlood(pkt, delay_millis, path_hash_size);
  } else {
    uint16_t codes[2];
    codes[0] = scope.calcTransportCode(pkt);
    codes[1] = 0;  // REVISIT: set to 'home' Region, for sender/return region?
    sendFlood(pkt, codes, delay_millis, path_hash_size);
  }
}

void RepeaterMesh::applyTempRadioParams(float freq, float bw, uint8_t sf, uint8_t cr, int timeout_mins) {
  set_radio_at = futureMillis(2000); // give CLI reply some time to be sent back, before applying temp radio params
  pending_freq = freq;
  pending_bw = bw;
  pending_sf = sf;
  pending_cr = cr;

  revert_radio_at = futureMillis(2000 + timeout_mins * 60 * 1000); // schedule when to revert radio params
}

// ZEPHCORE: ours.
void RepeaterMesh::flushPendingWrites() {
  if (_store && dirty_contacts_expiry) {
    acl.save(_store->getFS());
    dirty_contacts_expiry = 0;
  }
}

// ZEPHCORE: ours. Zephyr storage.
bool RepeaterMesh::formatFileSystem() {
  if (_store) {
    return _store->formatFileSystem();
  }
  return false;
}

void RepeaterMesh::sendSelfAdvertisement(int delay_millis, bool flood) {
  mesh::Packet *pkt = createSelfAdvert();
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

void RepeaterMesh::updateAdvertTimer() {
  if (_prefs.advert_interval > 0) { // schedule local advert timer
    next_local_advert = futureMillis(((uint32_t)_prefs.advert_interval) * 2 * 60 * 1000);
  } else {
    next_local_advert = 0; // stop the timer
  }
}

void RepeaterMesh::updateFloodAdvertTimer() {
  if (_prefs.flood_advert_interval > 0) { // schedule flood advert timer
    next_flood_advert = futureMillis(((uint32_t)_prefs.flood_advert_interval) * 60 * 60 * 1000);
  } else {
    next_flood_advert = 0; // stop the timer
  }
}

// ZEPHCORE: ours. No log file.
void RepeaterMesh::dumpLogFile() {
  // Logging to file not implemented in Zephyr version
  LOG_INF("Log dump not implemented");
}

// ZEPHCORE: ours. No runtime TX-power API.
void RepeaterMesh::setTxPower(int8_t power_dbm) {
  radio_set_tx_power(power_dbm);
}

// ZEPHCORE: ours. Through the LoRa adapter.
bool RepeaterMesh::setRxBoostedGain(bool enable) {
  return getRadioDriver(_radio).setRxBoost(enable);
}

#if 1  // ZEPHCORE: every radio family (was USE_LR2021); non-LR2021 adapters report unsupported
// ZEPHCORE: ours. Through the LoRa adapter.
bool RepeaterMesh::configSideDetectors(const uint8_t* sfs, uint8_t num) {
  return getRadioDriver(_radio).configSideDetectors(sfs, num);
}
#endif

// ZEPHCORE: ours. No <algorithm>; insertion sort.
void RepeaterMesh::formatNeighborsReply(char* reply) {
  char* dp = reply;

#if MAX_NEIGHBOURS > 0
  int16_t neighbours_count = 0;
  NeighbourInfo* sorted_neighbours[MAX_NEIGHBOURS];
  for (int i = 0; i < MAX_NEIGHBOURS; i++) {
    if (neighbours[i].heard_timestamp > 0) {
      sorted_neighbours[neighbours_count++] = &neighbours[i];
    }
  }

  simple_sort(sorted_neighbours, (int)neighbours_count,
      [](const NeighbourInfo* a, const NeighbourInfo* b) {
    return a->heard_timestamp > b->heard_timestamp;
      });

  for (int i = 0; i < neighbours_count && dp - reply < 134; i++) {
    NeighbourInfo* neighbour = sorted_neighbours[i];

    if (i > 0) *dp++ = '\n';

    char hex[10];
    mesh::Utils::toHex(hex, neighbour->id.pub_key, 4);

    uint32_t secs_ago = getRTCClock()->getCurrentTime() - neighbour->heard_timestamp;
    sprintf(dp, "%s:%u:%d", hex, secs_ago, neighbour->snr);
    while (*dp) dp++;
    if (_tag_neighbour_side) {  // ZEPHCORE: forwarder role
      *dp++ = ':';
      *dp++ = (char)('a' + neighbour->side);
      *dp = 0;
    }
  }
#endif

  if (dp == reply) {
    strcpy(dp, "-none-");
    dp += 6;
  }
  *dp = 0;
}

// ZEPHCORE: ours. NeighbourInfo::clear().
void RepeaterMesh::removeNeighbor(const uint8_t* pubkey, int key_len) {
#if MAX_NEIGHBOURS > 0
  for (int i = 0; i < MAX_NEIGHBOURS; i++) {
    if (memcmp(neighbours[i].id.pub_key, pubkey, key_len) == 0) {
      neighbours[i].clear();
    }
  }
#endif
}

void RepeaterMesh::startRegionsLoad() {
  temp_map.resetFrom(region_map);   // rebuild regions in a temp instance
  memset(load_stack, 0, sizeof(load_stack));
  load_stack[0] = &temp_map.getWildcard();
  region_load_active = true;
}

// ZEPHCORE: ours. Through RepeaterDataStore.
bool RepeaterMesh::saveRegions() {
  return region_map.save(_store->getFS());
}

void RepeaterMesh::onDefaultRegionChanged(const RegionEntry* r) {
  if (r) {
    region_map.getTransportKeysFor(*r, &default_scope, 1);
  } else {
    memset(default_scope.key, 0, sizeof(default_scope.key));
  }
}

// ZEPHCORE: ours. Our board handle.
void RepeaterMesh::formatStatsReply(char* reply) {
  StatsFormatHelper::formatCoreStats(reply, _board, *_ms, _err_flags, _mgr);
}

// ZEPHCORE: ours. StatsFormatHelper over the LoRa adapter.
void RepeaterMesh::formatRadioStatsReply(char* reply) {
  auto& radio_driver = getRadioDriver(_radio);
  StatsFormatHelper::formatRadioStats(reply, _radio, radio_driver, getTotalAirTime(), getReceiveAirTime());
}

// ZEPHCORE: ours. StatsFormatHelper over the LoRa adapter.
void RepeaterMesh::formatPacketStatsReply(char* reply) {
  auto& radio_driver = getRadioDriver(_radio);
  StatsFormatHelper::formatPacketStats(reply, radio_driver, getNumSentFlood(), getNumSentDirect(),
               getNumRecvFlood(), getNumRecvDirect());
}

// ZEPHCORE: ours. Through RepeaterDataStore.
void RepeaterMesh::saveIdentity(const mesh::LocalIdentity& new_id) {
  if (_store) {
    _store->saveIdentity(new_id);
  }
}

// ZEPHCORE: ours. Also clears the radio adapter counters.
void RepeaterMesh::clearStats() {
  auto& radio_driver = getRadioDriver(_radio);
  radio_driver.resetStats();
  radio_driver.resetDutyCycleTimeoutRestarts();
  resetStats();
  ((SimpleMeshTables *)getTables())->resetStats();
  _shared.twins_refused = 0;
  _filter.clearCounters();
}

// ZEPHCORE: ours. Reply-header budget, blank lines, uplink and neighbour CLI.
void RepeaterMesh::handleCommand(uint32_t sender_timestamp, char* command, char* reply) {
  if (region_load_active) {
    handleRegionLoadLine(sender_timestamp, command, reply);
    return;
  }

  /* Blank line: nothing to run.  The USB reader forwards these (see
   * cli_rx_bytes) because `region load` commits on one -- which is
   * handled above, before this returns. */
  if (StrHelper::isBlank(command)) { reply[0] = 0; return; }

  while (*command == ' ') command++;

  uint8_t hdr_used = 0;
  if (strlen(command) > 4 && command[2] == '|') {
    memcpy(reply, command, 3);
    reply += 3;
    command += 3;
    hdr_used = 3;
  }
  /* Tell the shared CLI how much of the caller's buffer is already spent, so
   * the self-limiting handlers do not write past temp[5 + CLI_REMOTE_REPLY_SIZE].
   * Set unconditionally: a stale value would shrink the next reply. */
  _cli.setReplyHeaderUsed(hdr_used);

#if IS_ENABLED(CONFIG_ZEPHCORE_REPEATER_UPLINK) && IS_ENABLED(CONFIG_MQTT_LIB)
  if (handleUplinkCommand(command, reply, CLI_REMOTE_REPLY_SIZE - hdr_used)) {
    return;
  }
#endif

  // ZEPHCORE: `filter ...` (dead-pair filter). The switch is a pref; the
  // table is kept and grows whether it is on or off.
  {
    FwdFilter::Cmd res = _filter.command(command, reply, CLI_REMOTE_REPLY_SIZE - hdr_used, filterNow(),
                                         _prefs.fwd_filter, _prefs.fwd_sweep);
    if (res == FwdFilter::CMD_ON || res == FwdFilter::CMD_OFF) {
      uint8_t on = res == FwdFilter::CMD_ON ? 1 : 0;
      if (_prefs.fwd_filter != on) {
        _prefs.fwd_filter = on;
        savePrefs();
      }
    } else if (res == FwdFilter::CMD_SWEEP_ON || res == FwdFilter::CMD_SWEEP_OFF) {
      uint8_t on = res == FwdFilter::CMD_SWEEP_ON ? 1 : 0;
      if (_prefs.fwd_sweep != on) {
        _prefs.fwd_sweep = on;
        savePrefs();
      }
    } else if (res == FwdFilter::CMD_CLEARED) {
      saveFilter();
    }
    if (res != FwdFilter::CMD_NOT_OURS) return;
  }

  // ACL commands - supports BOTH formats for app compatibility:
  //   Old Arduino: setperm {pubkey-hex} {permissions}   (pubkey is long, perms is short)
  //   MeshCore App: setperm {permissions} {pubkey-hex}  (perms is short 2-char hex, pubkey is long)
  // Detection: if first part is <= 2 chars, it's permissions; otherwise it's pubkey
  if (memcmp(command, "setperm ", 8) == 0) {
    char* first = &command[8];
    char* sp = strchr(first, ' ');
    if (sp == nullptr) {
      strcpy(reply, "Err - bad params");
    } else {
      *sp++ = 0;  // null terminate first part
      char* second = sp;

      // Detect format: if first part is short (1-2 chars), it's permissions
      int first_len = strlen(first);
      char* hex;
      uint8_t perms;

      if (first_len <= 2) {
        // App format: setperm {perms} {pubkey}
        perms = (uint8_t)strtol(first, nullptr, 16);
        hex = second;
      } else {
        // Arduino format: setperm {pubkey} {perms}
        hex = first;
        perms = (uint8_t)atoi(second);
      }

      uint8_t pubkey[PUB_KEY_SIZE];
      int hex_len = strlen(hex);
      if (hex_len > PUB_KEY_SIZE * 2) hex_len = PUB_KEY_SIZE * 2;
      if (mesh::Utils::fromHex(pubkey, hex_len / 2, hex)) {
        if (acl.applyPermissions(self_id, pubkey, hex_len / 2, perms)) {
          if (!dirty_contacts_expiry) dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);
          ClientInfo* c = acl.getClient(pubkey, hex_len / 2);  // ZEPHCORE: a new entry starts at the floor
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
      if (c->permissions == 0) continue;  // skip deleted (or guest) entries

      Serial.printf("%02X ", c->permissions);
      mesh::Utils::printHex(Serial, c->id.pub_key, PUB_KEY_SIZE);
      Serial.printf("\n");
    }
    reply[0] = 0;
  } else if (memcmp(command, "discover.neighbors", 18) == 0) {
    const char* sub = command + 18;
    while (*sub == ' ') sub++;
    if (*sub != 0) {
      strcpy(reply, "Err - discover.neighbors has no options");
    } else {
      sendNodeDiscoverReq();
      strcpy(reply, "OK - Discover sent");
    }
  } else {
    _cli.handleCommand(sender_timestamp, command, reply);
  }
}

// ZEPHCORE: ours. Deadline-driven maintenance.
void RepeaterMesh::loop() {
  mesh::Mesh::loop();

  if (next_flood_advert && millisHasNowPassed(next_flood_advert)) {
    mesh::Packet* pkt = createSelfAdvert();
    if (pkt) sendFloodScoped(default_scope, pkt, (uint32_t)0, _prefs.path_hash_mode + 1);
    updateFloodAdvertTimer();
    updateAdvertTimer();
  } else if (next_local_advert && millisHasNowPassed(next_local_advert)) {
    mesh::Packet* pkt = createSelfAdvert();
    if (pkt) sendZeroHop(pkt);
    updateAdvertTimer();
  }

  if (set_radio_at && millisHasNowPassed(set_radio_at)) {
    set_radio_at = 0;
    getRadioDriver(_radio).setRadioOverride(pending_freq, pending_bw, pending_sf, pending_cr);
    LOG_INF("Temp radio params applied");
  }

  if (revert_radio_at && millisHasNowPassed(revert_radio_at)) {
    revert_radio_at = 0;
    getRadioDriver(_radio).clearRadioOverride();
    LOG_INF("Radio params restored");
  }

  if (dirty_contacts_expiry && millisHasNowPassed(dirty_contacts_expiry)) {
    acl.save(_store->getFS());
    dirty_contacts_expiry = 0;
  }

#if IS_ENABLED(CONFIG_ZEPHCORE_REPEATER_UPLINK) && IS_ENABLED(CONFIG_MQTT_LIB)
  /* MQTT (re)connected — publish the initial "online" status here on the main
   * thread (the CONNACK callback only sets this flag, off-main). */
  if (atomic_cas(&_uplink_connect_pending, 1, 0)) {
    publishUplinkStatus("online");
  }
  if (_uplink_next_status_at && millisHasNowPassed(_uplink_next_status_at)) {
    publishUplinkStatus("online");
    _uplink_next_status_at = futureMillis(UPLINK_STATUS_INTERVAL_MS);
  }
  if (atomic_cas(&s_uplink_sntp_pending, 1, 0)) {
    /* SNTP set the clock (trusted) — arm suppression + drift envelope. */
    _timesync.noteManualSync((uint32_t)(k_uptime_get() / 1000));
  }
#endif

  timeSyncTick();
  if (_loads_shared) filterTick();  // ZEPHCORE: once per node

  uint32_t now = k_uptime_get();
  uptime_millis += now - last_millis;
  last_millis = now;
}

// ZEPHCORE: no hasPendingWork(). Upstream's main.cpp gates sleep on it; our
// event loop sleeps in k_event_wait() and wakes on deadlines (lld/07b).


/* ---- ZEPHCORE: methods upstream does not have ---- */

void RepeaterMesh::savePrefs() {
  if (_store) {
    _store->savePrefs(_prefs);
  }
}

void RepeaterMesh::freezeRadioParams(float freq, float bw, uint8_t sf, uint8_t cr) {
  auto& radio = getRadioDriver(_radio);
  if (!radio.hasRadioOverride()) {
    /* Holds the radio on the preset it is ALREADY running while _prefs
     * move ahead of it, so the learned CAD offset still applies — see
     * setRadioOverride(). */
    radio.setRadioOverride(freq, bw, sf, cr, /*visiting_new_preset=*/false);
  }
}

void RepeaterMesh::eraseLogFile() {
  // Logging to file not implemented in Zephyr version
  LOG_INF("Log erased");
}

bool RepeaterMesh::setFemRxGain(bool enable) {
  return getRadioDriver(_radio).setFemRxEnable(enable);
}

uint32_t RepeaterMesh::getDutyCycleTimeoutRestarts() const {
  return getRadioDriver(_radio).getDutyCycleTimeoutRestarts();
}

void RepeaterMesh::resetDutyCycleTimeoutRestarts() {
  getRadioDriver(_radio).resetDutyCycleTimeoutRestarts();
}

/* A continuation line during `region load` (started by startRegionsLoad()). */
void RepeaterMesh::handleRegionLoadLine(uint32_t sender_timestamp, char* command, char* reply) {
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
      handleCommand(sender_timestamp, command, reply);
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

uint32_t RepeaterMesh::msUntilNextMaintenance() {
  uint32_t now = (uint32_t)_ms->getMillis();
  uint32_t next = mesh::Mesh::msUntilNextMaintenance();

  /* Advert timers.  0 means "disabled" for both — flood defaults to 47 h,
   * periodic local advert is off unless configured. */
  if (next_flood_advert) {
    next = mesh::maintenanceSooner(next, mesh::maintenanceUntil(now, next_flood_advert));
  }
  if (next_local_advert) {
    next = mesh::maintenanceSooner(next, mesh::maintenanceUntil(now, next_local_advert));
  }

  /* Temporary radio params: apply, then revert. Both CLI-armed, both 0 when idle. */
  if (set_radio_at) {
    next = mesh::maintenanceSooner(next, mesh::maintenanceUntil(now, set_radio_at));
  }
  if (revert_radio_at) {
    next = mesh::maintenanceSooner(next, mesh::maintenanceUntil(now, revert_radio_at));
  }

  /* Deferred ACL write-back. */
  if (dirty_contacts_expiry) {
    next = mesh::maintenanceSooner(next, mesh::maintenanceUntil(now, dirty_contacts_expiry));
  }

#if IS_ENABLED(CONFIG_ZEPHCORE_REPEATER_UPLINK) && IS_ENABLED(CONFIG_MQTT_LIB)
  if (_uplink_next_status_at) {
    next = mesh::maintenanceSooner(next,
                 mesh::maintenanceUntil(now, _uplink_next_status_at));
  }
#endif

  /* Dead-pair filter: hourly tick, a save soon after a pair died or revived, and
   * the next lines of a table dump. */
  if (_loads_shared && _filter_tick_at) {
    next = mesh::maintenanceSooner(next, mesh::maintenanceUntil(now, _filter_tick_at));
  }
  if (_loads_shared && _filter_save_at) {
    next = mesh::maintenanceSooner(next, mesh::maintenanceUntil(now, _filter_save_at));
  }
  if (_loads_shared && _filter_dump_slot >= 0) {
    next = mesh::maintenanceSooner(next, mesh::maintenanceUntil(now, _filter_dump_at));
  }

  /* Mesh time sync evaluates at most every 15 min, and only when enabled. */
  if (_prefs.meshtimesync) {
    next = mesh::maintenanceSooner(
        next, _timesync.msUntilNextEval((uint32_t)(k_uptime_get() / 1000)));
  }

  return next;
}

void RepeaterMesh::timeSyncTick() {
  if (!_prefs.meshtimesync) return;
  if (!_timesync.runTick(*getRTCClock())) return;

  /* A forward step moves wall-clock-anchored bookkeeping with it. A backward
   * correction is slewed (the clock never goes back), so those stamps stay.
   * 0 = unset sentinel. */
  int64_t delta = _timesync.lastStepDelta();
  if (delta > 0) {
#if MAX_NEIGHBOURS > 0
    for (int i = 0; i < MAX_NEIGHBOURS; i++) {
      if (neighbours[i].heard_timestamp == 0) continue;
      neighbours[i].heard_timestamp += (uint32_t)delta;
    }
#endif
    for (int i = 0; i < acl.getNumClients(); i++) {
      ClientInfo* c = acl.getClientByIdx(i);
      if (c->last_activity == 0) continue;
      c->last_activity += (uint32_t)delta;
    }
  }
}
