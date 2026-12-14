/* Host-test stand-in for <zephyr/fs/fs.h> backed by the pinned LittleFS on a RAM
 * block device (support/lfs/host_fs.h). One volume, mounted at "/lfs", with the
 * flag mapping of Zephyr's LittleFS backend: FS_O_TRUNC does not exist there. */
#pragma once

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "lfs.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint8_t fs_mode_t;
#define FS_O_READ   0x01
#define FS_O_WRITE  0x02
#define FS_O_RDWR   (FS_O_READ | FS_O_WRITE)
#define FS_O_CREATE 0x10
#define FS_O_APPEND 0x20
#define FS_SEEK_SET 0
#define FS_SEEK_CUR 1
#define FS_SEEK_END 2

enum fs_dir_entry_type { FS_DIR_ENTRY_FILE = 0, FS_DIR_ENTRY_DIR };

struct fs_file_t {
	bool open;
	lfs_file_t file;
	struct lfs_file_config cfg;
	uint8_t cache[64];
};

struct fs_dirent {
	enum fs_dir_entry_type type;
	char name[256];
	size_t size;
};

struct fs_statvfs {
	unsigned long f_bsize;
	unsigned long f_frsize;
	unsigned long f_blocks;
	unsigned long f_bfree;
};

void fs_file_t_init(struct fs_file_t *f);
int fs_open(struct fs_file_t *f, const char *path, fs_mode_t flags);
int fs_close(struct fs_file_t *f);
ssize_t fs_read(struct fs_file_t *f, void *buf, size_t len);
ssize_t fs_write(struct fs_file_t *f, const void *buf, size_t len);
int fs_seek(struct fs_file_t *f, off_t off, int whence);
off_t fs_tell(struct fs_file_t *f);
int fs_truncate(struct fs_file_t *f, off_t len);
int fs_sync(struct fs_file_t *f);
int fs_stat(const char *path, struct fs_dirent *ent);
int fs_unlink(const char *path);
int fs_rename(const char *from, const char *to);
int fs_mkdir(const char *path);
int fs_statvfs(const char *path, struct fs_statvfs *st);
int fs_readmount(int *index, const char **name);

#ifdef __cplusplus
}
#endif
