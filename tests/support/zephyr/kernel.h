#pragma once
#include <cerrno>
#include <cstdint>
// Uptime only, not a simulated Zephyr scheduler: the time-sync target uses
// k_uptime_get(), the KISS modem k_uptime_get_32() and k_msleep(); each test
// file that needs one defines it over its own clock.
extern "C" int64_t k_uptime_get();
extern "C" uint32_t k_uptime_get_32();
extern "C" int32_t k_msleep(int32_t ms);
// The tests run on one thread: a lock only has to balance.
#ifndef K_FOREVER
#define K_FOREVER (-1)
#endif
struct k_mutex { int held; };
#define K_MUTEX_DEFINE(name) struct k_mutex name = {0}
inline int k_mutex_lock(struct k_mutex *m, int) { ++m->held; return 0; }
inline int k_mutex_unlock(struct k_mutex *m) { --m->held; return 0; }
