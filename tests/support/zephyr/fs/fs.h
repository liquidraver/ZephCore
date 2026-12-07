/* Host-test stand-in for <zephyr/fs/fs.h>: an empty filesystem. Every open
 * fails and nothing exists, so storage code links and runs on RAM state. */
#pragma once

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef uint8_t fs_mode_t;
#define FS_O_READ   0x01
#define FS_O_WRITE  0x02
#define FS_O_CREATE 0x10
#define FS_SEEK_SET 0
#define FS_SEEK_CUR 1
#define FS_SEEK_END 2

struct fs_file_t { int unused; };
struct fs_dirent { int type; char name[64]; size_t size; };

static inline void fs_file_t_init(struct fs_file_t *f) { f->unused = 0; }
static inline int fs_open(struct fs_file_t *, const char *, fs_mode_t) { return -ENOENT; }
static inline int fs_close(struct fs_file_t *) { return 0; }
static inline ssize_t fs_read(struct fs_file_t *, void *, size_t) { return -EIO; }
static inline ssize_t fs_write(struct fs_file_t *, const void *, size_t) { return -EIO; }
static inline int fs_seek(struct fs_file_t *, off_t, int) { return -EIO; }
static inline off_t fs_tell(struct fs_file_t *) { return -EIO; }
static inline int fs_stat(const char *, struct fs_dirent *) { return -ENOENT; }
static inline int fs_unlink(const char *) { return -ENOENT; }
static inline int fs_mkdir(const char *) { return -ENOENT; }
