#pragma once
#include <stdint.h>
static inline uint16_t sys_get_le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t sys_get_le32(const uint8_t *p) { return sys_get_le16(p) | (uint32_t)sys_get_le16(p + 2) << 16; }
static inline uint16_t sys_get_be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline uint32_t sys_get_be32(const uint8_t *p) { return (uint32_t)sys_get_be16(p) << 16 | sys_get_be16(p + 2); }
static inline uint64_t sys_get_be64(const uint8_t *p) { return (uint64_t)sys_get_be32(p) << 32 | sys_get_be32(p + 4); }
static inline void sys_put_be16(uint16_t v, uint8_t *p) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void sys_put_be32(uint32_t v, uint8_t *p) { sys_put_be16((uint16_t)(v >> 16), p); sys_put_be16((uint16_t)v, p + 2); }
static inline void sys_put_be64(uint64_t v, uint8_t *p) { sys_put_be32((uint32_t)(v >> 32), p); sys_put_be32((uint32_t)v, p + 4); }
