#pragma once

//#include <Arduino.h>
#include <mesh/Mesh.h>
#include <helpers/SharedSecretCache.h>  // ZEPHCORE

#define OUT_PATH_UNKNOWN   0xFF
// ZEPHCORE: offline-queue frames mark a message this device sent (the joystick
// UI's message previews reuse it). Never an over-the-air path_len.
#define OUT_PATH_SENT      0xFE

struct ContactInfo {
  mesh::Identity id;
  char name[32];
  uint8_t type;   // on of ADV_TYPE_*
  uint8_t flags;
  uint8_t out_path_len;
  // ZEPHCORE: no shared_secret(_valid) here, see getSharedSecret()
  uint8_t out_path[MAX_PATH_SIZE];
  uint32_t last_advert_timestamp;   // by THEIR clock
  uint32_t lastmod;  // by OUR clock
  int32_t gps_lat, gps_lon;    // 6 dec places
  uint32_t sync_since;

  const uint8_t* getSharedSecret(const mesh::LocalIdentity& self_id) const {
    return shared_secret_cache.get(self_id, id);  // ZEPHCORE: one small cache for all contacts
  }

  bool isFav() const { return flags & 0x01; }
  bool isTelemBaseAllowed() const { return flags & 0x02; }
  bool isTelemLocAllowed() const { return flags & 0x04; }
  bool isTelemEnvAllowed() const { return flags & 0x08; }
  bool isRemoteCLIAllowed() const { return flags & 0x10; }
  bool isEmptySlot() const {
    for (int i = 0; i < PUB_KEY_SIZE; i++) {
      if (id.pub_key[i] != 0) return false;
    }
    return true;
  }
};
