/*
 * SPDX-License-Identifier: MIT
 *
 * The server roles' low-battery mode (ADR 0020), off by default.
 *
 * Eco: GPS, LEDs, Radiacode reads and repeating off, by RAM override; the
 * radio still receives, so remote admin works. Entered below lowbatt_eco_mv,
 * or by `set eco on`; left at lowbatt_resume_mv.
 *
 * Hibernate: below lowbatt_sleep_mv the node reboots and waits before the radio
 * is started, with every load off, reading the battery every 10 minutes until
 * lowbatt_resume_mv or external power.
 *
 * The decisions are helpers/LowBattPolicy.h. Main thread only.
 */

#pragma once

#include <mesh/MeshCore.h>
#include <helpers/CommonCLI.h>
#include <helpers/NodePrefs.h>

/* Boot, after the prefs are loaded and before the radio or GPS start. Does not
 * return while the battery is too low to run. */
void low_battery_boot(mesh::MainBoard &board, mesh::RTCClock &clock, NodePrefs &prefs,
		      CommonCLICallbacks &callbacks);

/* Every pass of the event loop. It adds no wake of its own: with `lowbatt` and
 * `eco` off it reads nothing, else the battery at most once per 30 s. */
void low_battery_tick(void);

/* The node is in eco, automatic or manual: repeating is off. */
bool low_battery_eco_active(void);
/* ... because of a low battery. */
bool low_battery_auto_eco(void);
