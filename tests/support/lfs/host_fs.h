/* Test controls for the LittleFS-backed fs.h stand-in: a 32 x 4 KB RAM volume
 * with the geometry of the nRF52840 /lfs partition (boards/common/filesystem.dtsi). */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HOST_FS_BLOCK_SIZE  4096
#define HOST_FS_BLOCK_COUNT 32

/* Erases the device, formats and mounts it. */
void host_fs_format(void);

/* Power cycle: drops all in-memory state and mounts the device as it is. */
void host_fs_remount(void);

/* After ops more program/erase operations every further one fails, as if the
 * power were cut; negative disables. Cleared by host_fs_remount(). */
void host_fs_cut_after(long ops);

/* Program and erase operations so far. */
long host_fs_ops(void);

/* The raw device, for snapshots. */
uint8_t *host_fs_image(void);
size_t host_fs_image_size(void);

#ifdef __cplusplus
}
#endif
