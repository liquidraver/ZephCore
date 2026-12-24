/*
 * SPDX-License-Identifier: MIT
 */

#include "ZephyrFS.h"
#include <adapters/datastore/ZephyrFsUtil.h>
#include <stdio.h>
#include <string.h>

bool File::openRead(const char *path)
{
	close();
	fs_file_t_init(&_file);
	_open = fs_open(&_file, path, FS_O_READ) == 0;
	return _open;
}

bool File::openReplace(const char *path)
{
	close();
	_open = zephcore_fs_atomic_begin(&_file, path, "file");
	if (_open) {
		_write_ok = true;
		snprintf(_replaces, sizeof(_replaces), "%s", path);
	}
	return _open;
}

size_t File::read(uint8_t *buf, size_t size)
{
	if (!_open) {
		return 0;
	}
	ssize_t n = fs_read(&_file, buf, size);
	return n > 0 ? (size_t)n : 0;
}

size_t File::write(const uint8_t *buf, size_t size)
{
	if (!_open) {
		return 0;
	}
	ssize_t n = fs_write(&_file, buf, size);
	if (n < 0 || (size_t)n != size) {
		_write_ok = false;
	}
	return n > 0 ? (size_t)n : 0;
}

int File::read()
{
	uint8_t c;
	return read(&c, 1) == 1 ? c : -1;
}

int File::peek()
{
	int c = read();
	if (c >= 0) {
		fs_seek(&_file, -1, FS_SEEK_CUR);
	}
	return c;
}

int File::available()
{
	if (!_open) {
		return 0;
	}
	off_t pos = fs_tell(&_file);
	if (pos < 0 || fs_seek(&_file, 0, FS_SEEK_END) < 0) {
		return 0;
	}
	off_t end = fs_tell(&_file);
	fs_seek(&_file, pos, FS_SEEK_SET);
	return end > pos ? (int)(end - pos) : 0;
}

void File::close()
{
	if (!_open) {
		return;
	}
	_open = false;
	if (_replaces[0]) {
		zephcore_fs_atomic_commit(&_file, _replaces, _write_ok, "file");
		_replaces[0] = '\0';
	} else {
		fs_close(&_file);
	}
}

void ZephyrFS::fullPath(char *dest, size_t dest_len, const char *path) const
{
	snprintf(dest, dest_len, "%s%s%s", _root, path[0] == '/' ? "" : "/", path);
}

bool ZephyrFS::exists(const char *path)
{
	char full[64];
	fullPath(full, sizeof(full), path);
	struct fs_dirent entry;
	return fs_stat(full, &entry) == 0;
}

File ZephyrFS::open(const char *path, const char *mode, bool create)
{
	char full[64];
	fullPath(full, sizeof(full), path);
	File file;
	if (mode[0] == 'w') {
		file.openReplace(full);
	} else {
		file.openRead(full);
	}
	(void)create;
	return file;
}

bool ZephyrFS::remove(const char *path)
{
	char full[64];
	fullPath(full, sizeof(full), path);
	return fs_unlink(full) == 0;
}

bool ZephyrFS::mkdir(const char *path)
{
	char full[64];
	fullPath(full, sizeof(full), path);
	return fs_mkdir(full) == 0;
}
