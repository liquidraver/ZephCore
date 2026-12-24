#include <mesh/StaticPoolPacketManager.h>
#include <string.h>

// ZEPHCORE: log module for the pool's warnings.
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(zephcore_pktpool, CONFIG_ZEPHCORE_LORA_LOG_LEVEL);

// ZEPHCORE: static storage — no heap in the packet path. Upstream sizes the pool
// at runtime (new[]); here the pool is compile-time and file-local, shared by
// every manager (a packet may be freed by another manager than the one that
// allocated it), and each manager has its own send queue.
#define POOL_SIZE   ZC_PACKET_QUEUE_SIZE

namespace {

mesh::Packet packet_pool[POOL_SIZE];
StaticPoolPacketManager::PacketQueue unused;  // ZEPHCORE: one pool, shared
bool initialized = false;
uint32_t alloc_fails = 0;  // ZEPHCORE: getAllocFails()

// load up our unusued Packet pool (on first use: no static-init ordering hazard)
void init_pool() {
  if (initialized) return;
  initialized = true;
  for (int i = 0; i < POOL_SIZE; i++) {
    unused.add(&packet_pool[i], 0, 0);
  }
}

}  // namespace

mesh::Packet* StaticPoolPacketManager::allocNew() {
  init_pool();  // ZEPHCORE
  // ZEPHCORE: count the misses (getAllocFails()).
  mesh::Packet* pkt = unused.removeByIdx(0);  // just get first one (returns NULL if empty)
  if (pkt == NULL && alloc_fails < UINT32_MAX) alloc_fails++;
  return pkt;
}

void StaticPoolPacketManager::free(mesh::Packet* packet) {
  if (packet == NULL) return;
  if (!unused.add(packet, 0, 0)) {
    LOG_WRN("free: unused queue full, possible double-free");  // ZEPHCORE: WRN, not debug-only
  }
}

void StaticPoolPacketManager::queueOutbound(mesh::Packet* packet, uint8_t priority, uint32_t scheduled_for) {
  if (packet == NULL) return;
  if (send_queue.add(packet, priority, scheduled_for)) return;

  // ZEPHCORE: queue full — evict the least important entry if the new packet is
  // more important (lower number); otherwise drop the new one (as upstream).
  int worst = send_queue.findLowestPriority();
  if (worst >= 0 && send_queue._pri_table[worst] > priority) {
    uint8_t evicted_pri = send_queue._pri_table[worst];
    mesh::Packet* evicted = send_queue.removeByIdx(worst);
    LOG_WRN("queueOutbound: FULL — evicted type=%d pri=%d for type=%d pri=%d",
            evicted->getPayloadType(), evicted_pri, packet->getPayloadType(), priority);
    free(evicted);
    send_queue.add(packet, priority, scheduled_for);
  } else {
    LOG_WRN("queueOutbound: FULL (%d entries) — dropping type=%d pri=%d",
            send_queue.count(), packet->getPayloadType(), priority);
    free(packet);
  }
}

mesh::Packet* StaticPoolPacketManager::getNextOutbound(uint32_t now) {
  return send_queue.get(now);
}

int  StaticPoolPacketManager::getOutboundCount(uint32_t now) const {
  return send_queue.countBefore(now);
}

int  StaticPoolPacketManager::getOutboundTotal() const {
  return send_queue.count();
}

int StaticPoolPacketManager::getFreeCount() const {
  return unused.count();
}

mesh::Packet* StaticPoolPacketManager::getOutboundByIdx(int i) {
  return send_queue.itemAt(i);
}
mesh::Packet* StaticPoolPacketManager::removeOutboundByIdx(int i) {
  return send_queue.removeByIdx(i);
}

// ZEPHCORE: schedule access instead of the inbound queue.
uint32_t StaticPoolPacketManager::getOutboundSchedule(int i) const {
  return send_queue.scheduleAt(i);
}
uint8_t StaticPoolPacketManager::getOutboundPriority(int i) const {
  return send_queue.priorityAt(i);
}
uint8_t StaticPoolPacketManager::peekNextOutboundPriority(uint32_t now) const {
  return send_queue.peekPriority(now);
}

// ZEPHCORE: a packet that could not be sent goes back at the front, so get()
// picks it again before any equal-priority packet. It was just removed, so there
// is room; if not, the normal full-queue handling applies.
void StaticPoolPacketManager::requeueOutbound(mesh::Packet* packet, uint8_t priority, uint32_t scheduled_for) {
  if (packet == NULL) return;
  if (!send_queue.addFront(packet, priority, scheduled_for)) queueOutbound(packet, priority, scheduled_for);
}

// ZEPHCORE: see mesh::PacketManager.
uint32_t StaticPoolPacketManager::getAllocFails() const {
  return alloc_fails;
}
