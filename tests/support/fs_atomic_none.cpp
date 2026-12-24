// The <zephyr/fs/fs.h> stand-in is an empty filesystem: no replace can start.
// ZephyrFsUtil.c itself runs in zephcore_fs_unit, on LittleFS.
#include <adapters/datastore/ZephyrFsUtil.h>

bool zephcore_fs_atomic_begin(fs_file_t *, const char *, const char *) { return false; }
bool zephcore_fs_atomic_commit(fs_file_t *, const char *, bool, const char *) { return false; }
