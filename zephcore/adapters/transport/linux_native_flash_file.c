/*
 * Copyright (c) 2026 ZephCore
 * SPDX-License-Identifier: MIT
 *
 * Native Linux, host side (built into the native_simulator runner): name the
 * flash file after the host, meshcore_settings_<hostname>.bin, instead of the
 * flash simulator's flash.bin. Options registered here are parsed before the
 * command line, so an explicit --flash=<path> still wins.
 */

#include <stdio.h>
#include <unistd.h>

#include "nsi_cmdline_main_if.h"
#include "nsi_tasks.h"

static void zephcore_default_flash_file(void)
{
	static char option[128];
	static char *args[] = { option };
	char host[64];

	if (gethostname(host, sizeof(host)) != 0) {
		host[0] = '\0';
	}
	host[sizeof(host) - 1] = '\0';

	snprintf(option, sizeof(option), "--flash=meshcore_settings%s%s.bin",
		 host[0] != '\0' ? "_" : "", host);
	nsi_register_extra_args(1, args);
}

NSI_TASK(zephcore_default_flash_file, PRE_BOOT_1, 0);
