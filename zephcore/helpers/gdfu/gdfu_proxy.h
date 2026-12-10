/*
 * SPDX-License-Identifier: MIT
 * GDFU proxy mode for the companion: the node becomes a BLE <-> GFSK bridge
 * for the GDFU app (pt.meshcore.gdfu), so a phone can update nRF52 nodes that
 * run a GDFU bootloader over the radio. Entered at boot, left by reboot.
 */
#ifndef GDFU_PROXY_H
#define GDFU_PROXY_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** True when the user asked for proxy mode at this boot: the gdfu-proxy-btn
 *  alias held during boot, or else sw0 pressed within the window after it. */
bool gdfu_proxy_requested(void);

/** Runs proxy mode. Call before bt_enable() and before the LoRa radio is used.
 *  Never returns: it reboots back to the companion on exit. */
void gdfu_proxy_run(void);

#ifdef __cplusplus
}
#endif

#endif /* GDFU_PROXY_H */
