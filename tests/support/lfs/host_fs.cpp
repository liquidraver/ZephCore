// LittleFS-backed fs.h stand-in for host tests; see host_fs.h.
#include "host_fs.h"

#include <zephyr/fs/fs.h>

#include <cstring>

namespace {

constexpr const char *MOUNT = "/lfs";
uint8_t device[HOST_FS_BLOCK_SIZE * HOST_FS_BLOCK_COUNT];
long ops;
long cut_at = -1;
lfs_t volume;
bool mounted;

bool power_lost() { return cut_at >= 0 && ops >= cut_at; }

int bd_read(const lfs_config *, lfs_block_t block, lfs_off_t off, void *buf, lfs_size_t size)
{
	std::memcpy(buf, device + block * HOST_FS_BLOCK_SIZE + off, size);
	return 0;
}

int bd_prog(const lfs_config *, lfs_block_t block, lfs_off_t off, const void *buf, lfs_size_t size)
{
	if (power_lost()) return LFS_ERR_IO;
	ops++;
	uint8_t *dst = device + block * HOST_FS_BLOCK_SIZE + off;
	const uint8_t *src = static_cast<const uint8_t *>(buf);
	for (lfs_size_t i = 0; i < size; i++) dst[i] &= src[i];  // NOR: program only clears bits
	return 0;
}

int bd_erase(const lfs_config *, lfs_block_t block)
{
	if (power_lost()) return LFS_ERR_IO;
	ops++;
	std::memset(device + block * HOST_FS_BLOCK_SIZE, 0xFF, HOST_FS_BLOCK_SIZE);
	return 0;
}

int bd_sync(const lfs_config *) { return 0; }

// Geometry and cache sizes of boards/common/filesystem.dtsi.
const lfs_config config = [] {
	lfs_config c{};
	c.read = bd_read;
	c.prog = bd_prog;
	c.erase = bd_erase;
	c.sync = bd_sync;
	c.read_size = 16;
	c.prog_size = 16;
	c.block_size = HOST_FS_BLOCK_SIZE;
	c.block_count = HOST_FS_BLOCK_COUNT;
	c.block_cycles = 512;
	c.cache_size = 64;
	c.lookahead_size = 32;
	return c;
}();

void unmount()
{
	if (mounted) lfs_unmount(&volume);
	mounted = false;
}

void mount()
{
	unmount();
	mounted = lfs_mount(&volume, &config) == 0;
}

// "/lfs/x" -> "/x"; nullptr for a path outside the volume.
const char *inner(const char *path)
{
	size_t n = std::strlen(MOUNT);
	if (!mounted || std::strncmp(path, MOUNT, n) != 0) return nullptr;
	if (path[n] == '\0') return "/";
	return path[n] == '/' ? path + n : nullptr;
}

}  // namespace

extern "C" {

void host_fs_format(void)
{
	unmount();
	std::memset(device, 0xFF, sizeof(device));
	cut_at = -1;
	ops = 0;
	lfs_format(&volume, &config);
	mount();
}

void host_fs_remount(void)
{
	cut_at = -1;
	mount();
}

void host_fs_cut_after(long n) { cut_at = n < 0 ? -1 : ops + n; }
long host_fs_ops(void) { return ops; }
uint8_t *host_fs_image(void) { return device; }
size_t host_fs_image_size(void) { return sizeof(device); }

void fs_file_t_init(struct fs_file_t *f) { std::memset(f, 0, sizeof(*f)); }

int fs_open(struct fs_file_t *f, const char *path, fs_mode_t flags)
{
	const char *p = inner(path);
	if (!p) return -ENOENT;
	int lflags = 0;
	if ((flags & FS_O_RDWR) == FS_O_RDWR) lflags = LFS_O_RDWR;
	else if (flags & FS_O_WRITE) lflags = LFS_O_WRONLY;
	else lflags = LFS_O_RDONLY;
	if (flags & FS_O_CREATE) lflags |= LFS_O_CREAT;
	if (flags & FS_O_APPEND) lflags |= LFS_O_APPEND;
	std::memset(&f->cfg, 0, sizeof(f->cfg));
	f->cfg.buffer = f->cache;
	int rc = lfs_file_opencfg(&volume, &f->file, p, lflags, &f->cfg);
	f->open = rc == 0;
	return rc;
}

int fs_close(struct fs_file_t *f)
{
	if (!f->open) return 0;
	f->open = false;
	return mounted ? lfs_file_close(&volume, &f->file) : 0;
}

ssize_t fs_read(struct fs_file_t *f, void *buf, size_t len) { return lfs_file_read(&volume, &f->file, buf, len); }
ssize_t fs_write(struct fs_file_t *f, const void *buf, size_t len) { return lfs_file_write(&volume, &f->file, buf, len); }

int fs_seek(struct fs_file_t *f, off_t off, int whence)
{
	int w = whence == FS_SEEK_SET ? LFS_SEEK_SET : whence == FS_SEEK_CUR ? LFS_SEEK_CUR : LFS_SEEK_END;
	lfs_soff_t rc = lfs_file_seek(&volume, &f->file, off, w);
	return rc < 0 ? (int)rc : 0;
}

off_t fs_tell(struct fs_file_t *f) { return lfs_file_tell(&volume, &f->file); }
int fs_truncate(struct fs_file_t *f, off_t len) { return lfs_file_truncate(&volume, &f->file, len); }
int fs_sync(struct fs_file_t *f) { return lfs_file_sync(&volume, &f->file); }

int fs_stat(const char *path, struct fs_dirent *ent)
{
	const char *p = inner(path);
	if (!p) return -ENOENT;
	lfs_info info;
	int rc = lfs_stat(&volume, p, &info);
	if (rc < 0) return rc;
	ent->type = info.type == LFS_TYPE_DIR ? FS_DIR_ENTRY_DIR : FS_DIR_ENTRY_FILE;
	std::strncpy(ent->name, info.name, sizeof(ent->name) - 1);
	ent->name[sizeof(ent->name) - 1] = '\0';
	ent->size = info.size;
	return 0;
}

int fs_unlink(const char *path)
{
	const char *p = inner(path);
	return p ? lfs_remove(&volume, p) : -ENOENT;
}

int fs_rename(const char *from, const char *to)
{
	const char *a = inner(from);
	const char *b = inner(to);
	return a && b ? lfs_rename(&volume, a, b) : -ENOENT;
}

int fs_mkdir(const char *path)
{
	const char *p = inner(path);
	return p ? lfs_mkdir(&volume, p) : -ENOENT;
}

int fs_statvfs(const char *path, struct fs_statvfs *st)
{
	if (!inner(path)) return -ENOENT;
	lfs_ssize_t used = lfs_fs_size(&volume);
	if (used < 0) return (int)used;
	st->f_bsize = config.prog_size;
	st->f_frsize = config.block_size;
	st->f_blocks = config.block_count;
	st->f_bfree = config.block_count - (unsigned long)used;
	return 0;
}

int fs_readmount(int *index, const char **name)
{
	if (*index != 0 || !mounted) return -ENOENT;
	*name = MOUNT;
	(*index)++;
	return 0;
}

}  // extern "C"
