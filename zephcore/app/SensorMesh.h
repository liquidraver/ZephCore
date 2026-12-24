#pragma once

//#include <Arduino.h>   // needed for PlatformIO
#include <mesh/Mesh.h>

#include <helpers/sensors/TimeSeriesData.h>

// ZEPHCORE: Zephyr platform headers instead of RTClib, target.h and the
// per-platform file systems; storage goes through RepeaterDataStore.
#include <mesh/StaticPoolPacketManager.h>
#include <mesh/SimpleMeshTables.h>
#include <helpers/MeshTimeSync.h>
#include <helpers/NodePrefs.h>
#include <helpers/RateLimiter.h>
#include <helpers/TransportKeyStore.h>
#include "RepeaterDataStore.h"

#include <helpers/IdentityStore.h>
#include <helpers/AdvertDataHelpers.h>
#include <helpers/TxtDataHelpers.h>
#include <helpers/CommonCLI.h>
#include <helpers/StatsFormatHelper.h>
#include <helpers/ClientACL.h>
#include <helpers/ReplyEchoGuard.h>
#include <helpers/RegionMap.h>

#define PERM_RESERVED1         (1 << 2)
#define PERM_RESERVED2         (1 << 3)
#define PERM_RESERVED3         (1 << 4)
#define PERM_RESERVED4         (1 << 5)
#define PERM_RECV_ALERTS_LO    (1 << 6)   // low priority alerts
#define PERM_RECV_ALERTS_HI    (1 << 7)   // high priority alerts

// ZEPHCORE: the version is injected by CMakeLists.txt; these fallbacks only
// apply to builds that bypass it.
#ifndef FIRMWARE_BUILD_DATE
  #define FIRMWARE_BUILD_DATE   __DATE__
#endif

#ifndef FIRMWARE_VERSION
  #define FIRMWARE_VERSION   "v0.0.0-dev"
#endif

#define MAX_SEARCH_RESULTS     24
#define MAX_CONCURRENT_ALERTS   4

class SensorMesh : public mesh::Mesh, public CommonCLICallbacks {
public:
  SensorMesh(mesh::MainBoard& board, mesh::Radio& radio, mesh::MillisecondClock& ms, mesh::RNG& rng, mesh::RTCClock& rtc, mesh::MeshTables& tables);
  void begin(RepeaterDataStore* store);  // ZEPHCORE: was begin(FILESYSTEM* fs)
  void loop();
  void flushPendingWrites();  // ZEPHCORE: the lazy ACL save, now if one is waiting
  void handleCommand(ClientInfo* from, uint32_t sender_timestamp, char* command, char* reply);

  // CommonCLI callbacks
  const char* getFirmwareVer() override { return FIRMWARE_VERSION; }
  const char* getBuildDate() override { return FIRMWARE_BUILD_DATE; }
  const char* getRole() override { return "sensor"; }
  const char* getNodeName() { return _prefs.node_name; }
  NodePrefs* getNodePrefs() { return &_prefs; }
  void savePrefs() override;  // ZEPHCORE: through RepeaterDataStore
  bool formatFileSystem() override;
  void sendSelfAdvertisement(int delay_millis, bool flood) override;
  void updateAdvertTimer() override;
  void updateFloodAdvertTimer() override;
  void setLoggingOn(bool enable) override {  }
  void eraseLogFile() override { }
  void dumpLogFile() override { }
  void setTxPower(int8_t power_dbm) override;
  void formatNeighborsReply(char *reply) override {
    strcpy(reply, "not supported");
  }
  void formatStatsReply(char *reply) override;
  void formatRadioStatsReply(char *reply) override;
  void formatPacketStatsReply(char *reply) override;
  mesh::LocalIdentity& getSelfId() override { return self_id; }
  void saveIdentity(const mesh::LocalIdentity& new_id) override;
  void clearStats() override;  // ZEPHCORE: clears the radio and mesh counters
  void applyTempRadioParams(float freq, float bw, uint8_t sf, uint8_t cr, int timeout_mins) override;
  void startRegionsLoad() override;
  bool saveRegions() override;
  void onDefaultRegionChanged(const RegionEntry* r) override;

  float getTelemValue(uint8_t channel, uint8_t type);

  void sendFloodScoped(const TransportKey& scope, mesh::Packet* pkt, uint32_t delay_millis, uint8_t path_hash_size);
  void sendFloodReply(mesh::Packet* packet, unsigned long delay_millis, uint8_t path_hash_size);

  // ZEPHCORE: CommonCLICallbacks additions, as RoomServerMesh.
  bool setRxBoostedGain(bool enable) override;
  bool setFemRxGain(bool enable) override;
  bool configSideDetectors(const uint8_t* sfs, uint8_t num) override;
  void freezeRadioParams(float freq, float bw, uint8_t sf, uint8_t cr) override;
  uint32_t getDefaultGpsIntervalSec() const override { return CONFIG_ZEPHCORE_REPEATER_GPS_INTERVAL_SEC; }
  MeshTimeSync* getMeshTimeSync() override { return &_timesync; }
  void noteGPSTimeSync() { _timesync.noteGPSSync((uint32_t)(k_uptime_get() / 1000)); }
  float getContentionEstimate() const override {
    return getContentionTracker().getContentionEstimate();
  }
  uint32_t getLbtWindowSlots() const override { return lbtWindowSlots(); }
  uint32_t getDutyCycleTimeoutRestarts() const override;
  void resetDutyCycleTimeoutRestarts() override;
  // ZEPHCORE: folds this role's own deadlines (adverts, tempradio, ACL flush,
  // sensor reads, the alert queue, time sync) into the base maintenance
  // deadline, so the event loop arms one wake for loop() and maintenanceLoop().
  uint32_t msUntilNextMaintenance() override;

protected:
  // current telemetry data queries
  float getVoltage(uint8_t channel) { return getTelemValue(channel, LPP_VOLTAGE); }
  float getCurrent(uint8_t channel) { return getTelemValue(channel, LPP_CURRENT); }
  float getPower(uint8_t channel) { return getTelemValue(channel, LPP_POWER); }
  float getTemperature(uint8_t channel) { return getTelemValue(channel, LPP_TEMPERATURE); }
  float getRelativeHumidity(uint8_t channel) { return getTelemValue(channel, LPP_RELATIVE_HUMIDITY); }
  float getBarometricPressure(uint8_t channel) { return getTelemValue(channel, LPP_BAROMETRIC_PRESSURE); }
  float getAltitude(uint8_t channel) { return getTelemValue(channel, LPP_ALTITUDE); }
  bool  getGPS(uint8_t channel, float& lat, float& lon, float& alt);
  // ZEPHCORE: the app layer's configuration (src/main_sensor.cpp).
  bool findTelemValueIf(uint8_t channel, uint8_t type, float& value);
  void setReadInterval(uint32_t secs) { read_interval_secs = secs; }
  RepeaterDataStore* getStore() const { return _store; }

  // alerts
  enum AlertPriority : uint8_t { LOW_PRI_ALERT, HIGH_PRI_ALERT };

  struct Trigger {
    uint32_t timestamp;
    uint32_t expected_acks[4];
    AlertPriority pri;
    int8_t   curr_contact_idx;
    uint8_t  attempt;
    unsigned long send_expiry;
    char text[MAX_PACKET_PAYLOAD];

    Trigger() { text[0] = 0; }
    bool isTriggered() const { return text[0] != 0; }
  };
  void alertIf(bool condition, Trigger& t, AlertPriority pri, const char* text);

  virtual void onSensorDataRead() = 0;   // for app to implement
  virtual int querySeriesData(uint32_t start_secs_ago, uint32_t end_secs_ago, MinMaxAvg dest[], int max_num) = 0;  // for app to implement
  virtual bool handleCustomCommand(uint32_t sender_timestamp, char* command, char* reply) { return false; }

  // Mesh overrides
  // ZEPHCORE: no getAirtimeBudgetFactor(), calcRxDelay(), getCADEnabled() or
  // getAGCResetInterval(): our Dispatcher asks for a duty-cycle percentage, rx
  // delay is the adaptive contention window, CAD and AGC are the radio adapter's.
  uint8_t getDutyCyclePercent() const override { return zcDutyCyclePercent(_prefs.airtime_factor); }
  uint32_t getLbtCeilingMs() const override { return (uint32_t)_prefs.cad_ceiling * 1000U; }
  bool allowPacketForward(const mesh::Packet* packet) override;
  uint32_t getRetransmitDelay(const mesh::Packet* packet) override;
  uint32_t getDirectRetransmitDelay(const mesh::Packet* packet) override;
  int getInterferenceThreshold() const override;
  mesh::DispatcherAction onRecvPacket(mesh::Packet* pkt) override;
  void onAnonDataRecv(mesh::Packet* packet, const uint8_t* secret, const mesh::Identity& sender, uint8_t* data, size_t len) override;
  int searchPeersByHash(const uint8_t* hash) override;
  void getPeerSharedSecret(uint8_t* dest_secret, int peer_idx) override;
  void onPeerDataRecv(mesh::Packet* packet, uint8_t type, int sender_idx, const uint8_t* secret, uint8_t* data, size_t len) override;
  bool onPeerPathRecv(mesh::Packet* packet, int sender_idx, const uint8_t* secret, uint8_t* path, uint8_t path_len, uint8_t extra_type, uint8_t* extra, uint8_t extra_len) override;
  void onControlDataRecv(mesh::Packet* packet) override;
  void onAckRecv(mesh::Packet* packet, uint32_t ack_crc) override;

  // ZEPHCORE: as RoomServerMesh: logging, the mesh time sync, adaptive CAD.
  const char* getLogDateTime() override;
  void logRxRaw(float snr, float rssi, const uint8_t raw[], int len) override;
  void logRx(mesh::Packet* pkt, int len, float score) override;
  void logTx(mesh::Packet* pkt, int len) override;
  void logTxFail(mesh::Packet* pkt, int len) override;
  void logTxAttempt(const mesh::Packet* pkt, const char* outcome, uint32_t retry_ms) override;
  void onAdvertRecv(mesh::Packet* packet, const mesh::Identity& id, uint32_t timestamp, const uint8_t* app_data, size_t app_data_len) override;
  uint8_t getExtraAckTransmitCount() const override { return _prefs.multi_acks; }
  int formatFreqErrorStatus(char* buf, int cap) override { return _radio->formatFreqErrorStatus(buf, cap); }
  int formatCadStatus(char* buf, int cap) override { return _radio->formatCadStatus(buf, cap); }
  int formatLbtStats(char* buf, int cap) override { return formatLbtStatus(buf, cap); }
  void applyCadPrefs() override {
    _radio->setCadParams(_prefs.cad_auto != 0, _prefs.cad_offset,
                         _prefs.probe_interval, _prefs.cad_busycap,
                         _prefs.cad_base);
    _prefs.cad_offset = _radio->getCadOffset();
    _prefs.cad_base = _radio->cadBasePeak();
  }
  void resetCadStats() override { _radio->resetCadStats(); }
  void onCadOffsetChanged(int8_t offset) override {
    _prefs.cad_offset = offset;
    savePrefs();
  }

  virtual bool handleIncomingMsg(ClientInfo& from, uint32_t timestamp, uint8_t* data, uint8_t flags, size_t len);
  void sendAckTo(const ClientInfo& dest, uint32_t ack_hash, uint8_t path_hash_size=1);
private:
  // ZEPHCORE: our board handle and datastore instead of FILESYSTEM* _fs.
  mesh::MainBoard& _board;
  RepeaterDataStore* _store;
  unsigned long next_local_advert, next_flood_advert;
  NodePrefs _prefs;
  ClientACL  acl;
  ReplyEchoGuard _reply_echo;
  CommonCLI _cli;
  uint8_t reply_data[MAX_PACKET_PAYLOAD];
  unsigned long dirty_contacts_expiry;
  CayenneLPP telemetry;
  TransportKeyStore key_store;
  RegionMap region_map, temp_map;
  RegionEntry* recv_pkt_region;
  RegionEntry* load_stack[8];
  TransportKey default_scope;
  uint32_t last_read_time;
  uint32_t read_interval_secs;     // ZEPHCORE: upstream's SENSOR_READ_INTERVAL_SECS, settable
  int matching_peer_indexes[MAX_SEARCH_RESULTS];
  int num_alert_tasks;
  Trigger* alert_tasks[MAX_CONCURRENT_ALERTS];
  unsigned long set_radio_at, revert_radio_at;
  float pending_freq;
  float pending_bw;
  uint8_t pending_sf;
  uint8_t pending_cr;
  bool region_load_active;
  // ZEPHCORE: members upstream does not have, as RoomServerMesh.
  bool recv_pkt_unscoped_flood;    // UPSTREAM_TRACKER fad11c90
  RateLimiter login_fail_limiter;  // wrong-password attempts (MeshCore#2556)
  RateLimiter discover_limiter;    // node-discover replies, as the repeater
  uint32_t _replay_floor = 0;      // lowest last_timestamp this boot (begin())
  MeshTimeSync _timesync{FIRMWARE_BUILD_EPOCH, true};

  bool telemHasChanged(ClientInfo* c);
  uint8_t handleLoginReq(const mesh::Identity& sender, const uint8_t* secret, uint32_t sender_timestamp, const uint8_t* data, bool is_flood);
  uint8_t handleRequest(ClientInfo* from, uint32_t sender_timestamp, uint8_t req_type, uint8_t* payload, size_t payload_len, size_t max_len);  // ZEPHCORE: max_len
  mesh::Packet* createSelfAdvert();

  void sendAlert(const ClientInfo* c, Trigger* t);

  void timeSyncTick();  // ZEPHCORE
  void handleRegionLoadLine(ClientInfo* from, uint32_t sender_timestamp, char* command, char* reply);  // ZEPHCORE

  #if ENV_INCLUDE_GPS == 1
  void applyGpsPrefs() {
    if (sensors.getSettingByKey("gps_interval") != nullptr) {
      char interval[11];
      snprintf(interval, sizeof(interval), "%lu", (unsigned long)_prefs.gps_interval);
      sensors.setSettingValue("gps_interval", interval);
    }
    _prefs.getGpsPrefs()->apply(sensors);
  }
#endif
};
