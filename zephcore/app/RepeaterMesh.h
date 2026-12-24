#pragma once

//#include <Arduino.h>
#include <mesh/Mesh.h>
// ZEPHCORE: Zephyr platform headers instead of RTClib, target.h and the
// per-platform file systems; storage goes through RepeaterDataStore.
#include <zephyr/sys/atomic.h>
#include <mesh/StaticPoolPacketManager.h>
#include <mesh/SimpleMeshTables.h>
#include <helpers/MeshTimeSync.h>
#include <helpers/NodePrefs.h>
#include "RepeaterDataStore.h"
#include "LowBattery.h"  // ZEPHCORE
#if IS_ENABLED(CONFIG_ZEPHCORE_REPEATER_UPLINK)
#include "observer_creds.h"
#endif

#include <helpers/AdvertDataHelpers.h>
#include <helpers/ClientACL.h>
#include <helpers/CommonCLI.h>
#include <helpers/IdentityStore.h>
#include <helpers/StatsFormatHelper.h>
#include <helpers/TxtDataHelpers.h>
#include <helpers/RegionMap.h>
#include <helpers/RoutingPolicy.h>
#include <helpers/TransportKeyStore.h>
#include <helpers/RateLimiter.h>
#include <helpers/ReplyEchoGuard.h>
#include <helpers/FwdFilter.h>
#include <helpers/TwinGuard.h>

struct RepeaterStats {
  uint16_t batt_milli_volts;
  uint16_t curr_tx_queue_len;
  int16_t  noise_floor;
  int16_t  last_rssi;
  uint32_t n_packets_recv;
  uint32_t n_packets_sent;
  uint32_t total_air_time_secs;
  uint32_t total_up_time_secs;
  uint32_t n_sent_flood, n_sent_direct;
  uint32_t n_recv_flood, n_recv_direct;
  uint16_t err_events;                // was 'n_full_events'
  int16_t  last_snr;   // x 4
  uint16_t n_direct_dups, n_flood_dups;
  uint32_t total_rx_air_time_secs;
  uint32_t n_recv_errors;
};

struct NeighbourInfo {
  mesh::Identity id;
  uint32_t advert_timestamp;
  uint32_t heard_timestamp;
  int8_t snr; // multiplied by 4, user should divide to get float value
  uint8_t side; // ZEPHCORE: radio it was heard on (forwarder role; 0 elsewhere)

  // ZEPHCORE: in place of upstream's NeighbourInfo() value-initialisation.
  void clear() {
    id = mesh::Identity();
    advert_timestamp = 0;
    heard_timestamp = 0;
    snr = 0;
    side = 0;
  }
};

// ZEPHCORE: the version is injected by CMakeLists.txt; these fallbacks only
// apply to builds that bypass it.
#ifndef FIRMWARE_BUILD_DATE
  #define FIRMWARE_BUILD_DATE   __DATE__
#endif

#ifndef FIRMWARE_VERSION
  #define FIRMWARE_VERSION   "v0.0.0-dev"
#endif

#define FIRMWARE_ROLE "repeater"

#define PACKET_LOG_FILE  "/packet_log"

// ZEPHCORE: table size from Kconfig.
#ifndef MAX_NEIGHBOURS
  #ifdef CONFIG_ZEPHCORE_MAX_NEIGHBOURS
    #define MAX_NEIGHBOURS  CONFIG_ZEPHCORE_MAX_NEIGHBOURS
  #else
    #define MAX_NEIGHBOURS  50
  #endif
#endif

/* ZEPHCORE: the state one node identity keeps however many radios it drives.
 * A repeater owns one; the forwarder role's two sides share one, so clients,
 * regions, neighbours, filter, twin guard, login limit and time sync are the
 * node's, not a radio's. */
struct RepeaterShared {
  TransportKeyStore key_store;
  RegionMap region_map{key_store};
  ClientACL acl;
  FwdFilter filter;
  TwinGuard twins;                 // damaged copies of forwarded floods (LLD 02 section 30)
  uint32_t twins_refused = 0;      // since boot or `clear stats`
  /* Failed-login rate limit: 4 wrong-password attempts per 180 s, as
   * anon_limiter. Per node, not per sender or radio (MeshCore#2556). */
  RateLimiter login_fail_limiter{4, 180};
  MeshTimeSync timesync{FIRMWARE_BUILD_EPOCH};
#if MAX_NEIGHBOURS
  NeighbourInfo neighbours[MAX_NEIGHBOURS];
#endif
  uint8_t client_side[MAX_CLIENTS];  // side each ACL entry's out_path was learned on

  RepeaterShared() {
#if MAX_NEIGHBOURS
    for (int i = 0; i < MAX_NEIGHBOURS; i++) neighbours[i].clear();
#endif
    memset(client_side, 0, sizeof(client_side));
  }
};

class RepeaterMesh : public mesh::Mesh, public CommonCLICallbacks {
  // ZEPHCORE: our board handle and datastore instead of FILESYSTEM* _fs.
  mesh::MainBoard& _board;
  // ZEPHCORE: the node state, before _cli (which is built from it).
  RepeaterShared& _shared;
  ClientACL& acl;
  TransportKeyStore& key_store;
  RegionMap& region_map;
  RepeaterDataStore* _store;
  uint32_t last_millis;
  uint64_t uptime_millis;
  unsigned long next_local_advert, next_flood_advert;
  bool _logging;
  NodePrefs _prefs;
  CommonCLI _cli;
  uint8_t reply_data[MAX_PACKET_PAYLOAD];
  uint8_t reply_path[MAX_PATH_SIZE];
  uint8_t reply_path_len;
  RegionMap temp_map;
  RegionEntry* load_stack[8];
  RegionEntry* recv_pkt_region;
  // ZEPHCORE: a null recv_pkt_region means either a DIRECT request or an
  // un-scoped flood our wildcard denies, and sendFloodReply() treats them
  // differently, so the route type is recorded (UPSTREAM_TRACKER fad11c90).
  bool recv_pkt_unscoped_flood;
  TransportKey default_scope;
  RateLimiter discover_limiter, anon_limiter;
  RateLimiter& login_fail_limiter;  // ZEPHCORE: the node's, in RepeaterShared
  ReplyEchoGuard _reply_echo;      // ZEPHCORE: our last CLI replies, refused as commands
  uint32_t _replay_floor = 0;      // ZEPHCORE: lowest last_timestamp this boot (begin())
  FwdFilter& _filter;              // ZEPHCORE: dead-pair filter, the node's (LLD 07 section 35)
  unsigned long _filter_tick_at = 0;  // ZEPHCORE: next hourly filter tick
  unsigned long _filter_save_at = 0;  // ZEPHCORE: save soon after a pair died or revived, 0 = none
  unsigned long _filter_routine_at = 0;  // ZEPHCORE: earliest routine save of other changes
  int _filter_dump_slot = -1;  // ZEPHCORE: next slot of a paced table dump, -1 = none
  unsigned long _filter_dump_at = 0;  // ZEPHCORE: when the dump's next lines are due
  uint32_t pending_discover_tag;
  unsigned long pending_discover_until;
  bool region_load_active;
  unsigned long dirty_contacts_expiry;
#if MAX_NEIGHBOURS
  NeighbourInfo* neighbours;       // ZEPHCORE: _shared.neighbours
#endif
  CayenneLPP telemetry;
  unsigned long set_radio_at, revert_radio_at;
  float pending_freq;
  float pending_bw;
  uint8_t pending_sf;
  uint8_t pending_cr;
  int  matching_peer_indexes[MAX_CLIENTS];
  // ZEPHCORE: mesh time sync and the MQTT uplink.
  MeshTimeSync& _timesync;
#if IS_ENABLED(CONFIG_ZEPHCORE_REPEATER_UPLINK)
  ObserverCreds _uplink_creds;
  bool _uplink_reboot_required;
  char _uplink_pubkey_hex[PUB_KEY_SIZE * 2 + 1];
  char _uplink_packets_topic[160];
  char _uplink_status_topic[160];
  float _uplink_last_score;
  float _uplink_last_rssi;
  uint8_t _uplink_last_raw[MAX_TRANS_UNIT];
  int _uplink_last_raw_len;
  unsigned long _uplink_next_status_at;
  // Set by the MQTT CONNACK callback (publisher thread), drained on the main
  // thread in maintenanceLoop().
  atomic_t _uplink_connect_pending;
#endif

  void putNeighbour(const mesh::Identity& id, uint32_t timestamp, float snr);
  uint8_t handleLoginReq(const mesh::Identity& sender, const uint8_t* secret, uint32_t sender_timestamp, const uint8_t* data, bool is_flood);
  // ZEPHCORE: each takes data_len so the reply path is bounded by the bytes received.
  uint8_t handleAnonRegionsReq(const mesh::Identity& sender, uint32_t sender_timestamp, const uint8_t* data, size_t data_len);
  uint8_t handleAnonOwnerReq(const mesh::Identity& sender, uint32_t sender_timestamp, const uint8_t* data, size_t data_len);
  uint8_t handleAnonClockReq(const mesh::Identity& sender, uint32_t sender_timestamp, const uint8_t* data, size_t data_len);
  int handleRequest(ClientInfo* sender, uint32_t sender_timestamp, uint8_t* payload, size_t payload_len);
  mesh::Packet* createSelfAdvert();

  bool isLooped(const mesh::Packet* packet, const uint8_t max_counters[]);
  bool pathHasSelf(const mesh::Packet* packet);  // ZEPHCORE
  void loadFilter();  // ZEPHCORE
  void saveFilter();  // ZEPHCORE
  void filterTick();  // ZEPHCORE
  void filterLogTable();  // ZEPHCORE: packet-logging builds only
  void filterLogTableStep();  // ZEPHCORE
  void packetLogRequest(const mesh::Packet* packet, bool refused);  // ZEPHCORE
  // ZEPHCORE: the filter's 16-bit minute clock, from uptime.
  static uint16_t filterNow();
  static constexpr uint32_t FILTER_TICK_MS = 60UL * 60UL * 1000UL;
  static constexpr uint32_t FILTER_SAVE_SOON_MS = 60UL * 1000UL;
  static constexpr uint32_t FILTER_SAVE_MS = 6UL * 60UL * 60UL * 1000UL;
  static constexpr int FILTER_DUMP_LINES = 8;
  static constexpr uint32_t FILTER_DUMP_GAP_MS = 100;

  void timeSyncTick();  // ZEPHCORE
  void handleRegionLoadLine(uint32_t sender_timestamp, char* command, char* reply);  // ZEPHCORE

protected:
  // ZEPHCORE: which radio this mesh drives (forwarder role: 0 = a, 1 = b; a
  // repeater is always 0), and whether begin() loads the shared state. The
  // forwarder's second side finds it loaded by the first.
  uint8_t _side = 0;
  bool _loads_shared = true;
  bool _tag_neighbour_side = false;  // `neighbors` lines end in :a / :b
  bool isRegionLoadActive() const { return region_load_active; }
  RepeaterShared& shared() { return _shared; }
  // An admin request arrived on this side: forget an out_path learned on the
  // other one, so the reply is routed from here.
  void noteClientSide(ClientInfo* client);
  RepeaterDataStore* getStore() const { return _store; }

  // ZEPHCORE: our Dispatcher asks for a duty-cycle percentage.
  uint8_t getDutyCyclePercent() const override {
    // Arduino formula: duty% = 100 / (af + 1). af=0 -> 100%, af=9 -> 10%.
    return zcDutyCyclePercent(_prefs.airtime_factor);
  }
  uint32_t getLbtCeilingMs() const override { return (uint32_t)_prefs.cad_ceiling * 1000U; }  // ZEPHCORE

  // ZEPHCORE: `set repeat off`, or eco (app/LowBattery.h).
  bool repeatOff() const { return _prefs.disable_fwd || low_battery_eco_active(); }
  bool allowPacketForward(const mesh::Packet* packet) override;
  // ZEPHCORE: the role's own refusal, asked by allowPacketForward() after its
  // checks and before it records the packet (dead-pair filter, twin guard).
  virtual bool roleAllowsForward(const mesh::Packet* packet) { (void)packet; return true; }
  bool filterRecvFloodPacket(mesh::Packet* packet) override;  // ZEPHCORE
  const char* getLogDateTime() override;
  void logRxRaw(float snr, float rssi, const uint8_t raw[], int len) override;

  void logRx(mesh::Packet* pkt, int len, float score) override;
  void logTx(mesh::Packet* pkt, int len) override;
  void logTxFail(mesh::Packet* pkt, int len) override;
  void logTxAttempt(const mesh::Packet* pkt, const char* outcome, uint32_t retry_ms) override;

  uint32_t getRetransmitDelay(const mesh::Packet* packet) override;
  uint32_t getDirectRetransmitDelay(const mesh::Packet* packet) override;

  int getInterferenceThreshold() const override {
    return _prefs.interference_threshold;
  }
  uint8_t getExtraAckTransmitCount() const override {
    return _prefs.multi_acks;
  }

  // ZEPHCORE: adaptive CAD.
  int formatFreqErrorStatus(char* buf, int cap) override {
    return _radio->formatFreqErrorStatus(buf, cap);
  }
  int formatCadStatus(char* buf, int cap) override {
    return _radio->formatCadStatus(buf, cap);
  }
  int formatLbtStats(char* buf, int cap) override {
    return formatLbtStatus(buf, cap);
  }
  uint8_t getLbtCadSymbols() override { return _radio->getLbtCadSymbols(); }
  bool setLbtCadSymbols(uint8_t n) override { return _radio->setLbtCadSymbols(n); }
  void applyCadPrefs() override {
    _radio->setCadParams(_prefs.cad_auto != 0, _prefs.cad_offset,
                         _prefs.probe_interval, _prefs.cad_busycap,
                         _prefs.cad_base);
    _prefs.cad_offset = _radio->getCadOffset();
    _prefs.cad_base = _radio->cadBasePeak();
  }
  void resetCadStats() override {
    _radio->resetCadStats();
  }
  void onCadOffsetChanged(int8_t offset) override {
    // Staircase steps are hours apart: persisting at once is fine for wear.
    _prefs.cad_offset = offset;
    savePrefs();
  }

  mesh::DispatcherAction onRecvPacket(mesh::Packet* pkt) override;

  void onAnonDataRecv(mesh::Packet* packet, const uint8_t* secret, const mesh::Identity& sender, uint8_t* data, size_t len) override;
  int searchPeersByHash(const uint8_t* hash) override;
  void getPeerSharedSecret(uint8_t* dest_secret, int peer_idx) override;
  void onAdvertRecv(mesh::Packet* packet, const mesh::Identity& id, uint32_t timestamp, const uint8_t* app_data, size_t app_data_len);
  void onPeerDataRecv(mesh::Packet* packet, uint8_t type, int sender_idx, const uint8_t* secret, uint8_t* data, size_t len) override;
  bool onPeerPathRecv(mesh::Packet* packet, int sender_idx, const uint8_t* secret, uint8_t* path, uint8_t path_len, uint8_t extra_type, uint8_t* extra, uint8_t extra_len) override;
  void onControlDataRecv(mesh::Packet* packet) override;

  void sendFloodReply(mesh::Packet* packet, unsigned long delay_millis, uint8_t path_hash_size);

#if IS_ENABLED(CONFIG_ZEPHCORE_REPEATER_UPLINK)
  // ZEPHCORE: MQTT uplink (app/RepeaterUplink.cpp).
  bool handleUplinkCommand(const char *command, char *reply, size_t cap);
  void markUplinkRebootRequired() { _uplink_reboot_required = true; }
  bool isUplinkEnabled() const { return (_uplink_creds._reserved[0] & 0x01) != 0; }
  void setUplinkEnabled(bool en) {
    if (en) {
      _uplink_creds._reserved[0] |= 0x01;
    } else {
      _uplink_creds._reserved[0] &= (uint8_t)~0x01;
    }
  }
  bool saveUplinkCreds();
  void publishUplinkPacket(mesh::Packet *pkt);
  void publishUplinkStatus(const char *status);
#endif

public:
  RepeaterMesh(mesh::MainBoard& board, mesh::Radio& radio, mesh::MillisecondClock& ms, mesh::RNG& rng, mesh::RTCClock& rtc, mesh::MeshTables& tables,
               RepeaterShared& shared, mesh::PacketManager& mgr);  // ZEPHCORE: node state and packet manager from the role

  void begin(RepeaterDataStore* store);  // ZEPHCORE: was begin(FILESYSTEM* fs)
  void sendNodeDiscoverReq();
  const char* getFirmwareVer() override { return FIRMWARE_VERSION; }
  const char* getBuildDate() override { return FIRMWARE_BUILD_DATE; }
  const char* getRole() override { return FIRMWARE_ROLE; }
  const char* getNodeName() { return _prefs.node_name; }
  NodePrefs* getNodePrefs() {
    return &_prefs;
  }
  bool isHiddenNode() const {
    return _prefs.advert_interval == 0 && _prefs.flood_advert_interval == 0;
  }

  void savePrefs() override;  // ZEPHCORE: through RepeaterDataStore

  void sendFloodScoped(const TransportKey& scope, mesh::Packet* pkt, uint32_t delay_millis, uint8_t path_hash_size);

  // CommonCLICallbacks
  void applyTempRadioParams(float freq, float bw, uint8_t sf, uint8_t cr, int timeout_mins) override;
  bool formatFileSystem() override;
  void sendSelfAdvertisement(int delay_millis, bool flood) override;
  void updateAdvertTimer() override;
  void updateFloodAdvertTimer() override;

  void setLoggingOn(bool enable) override { _logging = enable; }

  void eraseLogFile() override;  // ZEPHCORE: no log file

  void dumpLogFile() override;
  void setTxPower(int8_t power_dbm) override;
  void formatNeighborsReply(char *reply) override;
  void removeNeighbor(const uint8_t* pubkey, int key_len) override;
  void formatStatsReply(char *reply) override;
  void formatRadioStatsReply(char *reply) override;
  void formatPacketStatsReply(char *reply) override;
  void startRegionsLoad() override;
  bool saveRegions() override;
  void onDefaultRegionChanged(const RegionEntry* r) override;

  mesh::LocalIdentity& getSelfId() override { return self_id; }

  void saveIdentity(const mesh::LocalIdentity& new_id) override;
  void clearStats() override;

  // ZEPHCORE: virtual, so the forwarder routes per-side keys to a side.
  virtual void handleCommand(uint32_t sender_timestamp, char* command, char* reply);
  void loop();
  void flushPendingWrites();  // ZEPHCORE: the lazy ACL save, now if one is waiting

  // ZEPHCORE: no hasPendingWork(); the event loop never polls for it.

  bool setRxBoostedGain(bool enable) override;

  // ZEPHCORE: every radio family, not only LR2021 (the others report unsupported).
  bool configSideDetectors(const uint8_t* sfs, uint8_t num) override;

  // ZEPHCORE: CommonCLICallbacks additions.
  uint32_t getDefaultGpsIntervalSec() const override { return CONFIG_ZEPHCORE_REPEATER_GPS_INTERVAL_SEC; }
  void freezeRadioParams(float freq, float bw, uint8_t sf, uint8_t cr) override;
  bool setFemRxGain(bool enable) override;
  MeshTimeSync* getMeshTimeSync() override { return &_timesync; }
  void noteGPSTimeSync() { _timesync.noteGPSSync((uint32_t)(k_uptime_get() / 1000)); }
  float getContentionEstimate() const override {
    return getContentionTracker().getContentionEstimate();
  }
  uint32_t getLbtWindowSlots() const override { return lbtWindowSlots(); }
  // Duty-cycle false-preamble re-arms (SX126x only; others return 0).
  uint32_t getDutyCycleTimeoutRestarts() const override;
  void resetDutyCycleTimeoutRestarts() override;
  uint32_t getTwinsRefused() const override { return _shared.twins_refused; }  // ZEPHCORE

  // ZEPHCORE: folds this role's own deadlines (adverts, tempradio, ACL flush,
  // uplink status, time sync) into the base maintenance deadline, so the event
  // loop arms one wake for loop() and maintenanceLoop().
  uint32_t msUntilNextMaintenance() override;
};
