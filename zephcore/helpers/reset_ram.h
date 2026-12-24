/*
 * SPDX-License-Identifier: MIT
 * ZC_RESET_RAM: a static variable that keeps its value across a reset that
 * keeps RAM (reboot, crash, watchdog) and is not cleared at boot. ESP32 has it
 * in RTC slow memory: the bootloader may reuse ordinary noinit RAM. Power-on
 * leaves garbage, so store a magic with the value.
 */

#pragma once

#include <zephyr/toolchain.h>
#include <zephyr/linker/section_tags.h>

#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_ESP32)
#define ZC_RESET_RAM Z_GENERIC_SECTION(.rtc_noinit)
#else
#define ZC_RESET_RAM __noinit
#endif
