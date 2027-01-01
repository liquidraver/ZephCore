/*
 * SPDX-License-Identifier: Apache-2.0
 * The SX126x on the ZephCore operation layer (common/lora_radio_zc.c): its
 * chip ops, the duty-cycle parked-RX watchdog, and the extension API of
 * sx126x_ext.h that the layer answers. ADR 0016.
 */

#ifndef ZEPHYR_DRIVERS_LORA_SX126X_SX126X_ZC_H_
#define ZEPHYR_DRIVERS_LORA_SX126X_SX126X_ZC_H_

#include <zephyr/device.h>

void sx126x_zc_init(const struct device *dev);
/* Re-arm the parked-RX watchdog, from every duty-cycle (re)start. Lock held. */
void sx126x_zc_dc_watchdog_kick(const struct device *dev);

#endif /* ZEPHYR_DRIVERS_LORA_SX126X_SX126X_ZC_H_ */
