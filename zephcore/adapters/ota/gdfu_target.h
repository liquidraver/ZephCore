/*
 * SPDX-License-Identifier: MIT
 * GDFU target: receive a firmware image over GFSK into MCUboot slot1.
 *
 * `start gdfu` requests the mode and reboots; main() then runs it instead of
 * the mesh, as the GDFU bootloader does on nRF52.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The ID the node beacons: the low 32 bits of the chip's MAC address. */
uint32_t gdfu_target_id(void);

/* Enter the mode at the next reset, in the band of the LoRa frequency. */
void gdfu_target_request(float lora_mhz);

/* Whether this boot was asked to; clears the request. */
bool gdfu_target_take_request(void);

/* Blocks until an image is activated or nothing used the mode for 10 min.
 * The caller resets the board. */
void gdfu_target_run(void);

#ifdef __cplusplus
}
#endif
