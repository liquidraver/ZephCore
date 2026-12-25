/*
 * SPDX-License-Identifier: MIT
 * ZephyrFsChunks - a list of fixed-size records kept as chunk files.
 */

#include "ZephyrFsChunks.h"
#include "ZephyrFsUtil.h"

#include <stdio.h>
#include <string.h>
#include <zephyr/fs/fs.h>
#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(zephcore_fs, CONFIG_ZEPHCORE_DATASTORE_LOG_LEVEL);

#define CHUNK_PATH_MAX 48

bool zephcore_chunks_path(char *buf, size_t cap, const char *base, uint32_t idx)
{
	int n = snprintf(buf, cap, "%s.%03u", base, (unsigned)idx);

	return n > 0 && (size_t)n < cap;
}

static bool marker_path(char *buf, size_t cap, const char *base)
{
	int n = snprintf(buf, cap, "%s.mig", base);

	return n > 0 && (size_t)n < cap;
}

/* Whole records in one block of the volume holding base; 0 on error. */
static uint32_t records_per_chunk(const char *base, size_t rec_size)
{
	struct fs_statvfs st;

	if (rec_size == 0 || rec_size > ZEPHCORE_CHUNKS_REC_MAX) {
		return 0;
	}
	if (fs_statvfs(base, &st) < 0) {
		return 0;
	}
	return (uint32_t)(st.f_frsize / rec_size);
}

/* Whole records in the file at path; false if it cannot be stat'ed. */
static bool record_count(const char *path, size_t rec_size, uint32_t *count)
{
	struct fs_dirent ent;

	if (fs_stat(path, &ent) < 0) {
		return false;
	}
	*count = (uint32_t)(ent.size / rec_size);
	return true;
}

/* Removes chunk files from index from on, and the temp of the first absent one. */
static bool remove_from(const char *base, uint32_t from)
{
	char path[CHUNK_PATH_MAX];
	char tmp[CHUNK_PATH_MAX + 4];

	for (uint32_t i = from;; i++) {
		if (!zephcore_chunks_path(path, sizeof(path), base, i)) {
			return false;
		}
		snprintf(tmp, sizeof(tmp), "%s.tmp", path);
		if (!zephcore_fs_remove(tmp)) {
			return false;
		}
		if (!zephcore_fs_exists(path)) {
			return true;
		}
		if (fs_unlink(path) < 0) {
			return false;
		}
	}
}

/* ── Migration from a single file ─────────────────────────────────── */

struct copy_ctx {
	struct fs_file_t *src;
	uint32_t records;
	size_t rec_size;
};

static bool copy_records(struct fs_file_t *dst, void *arg)
{
	struct copy_ctx *c = (struct copy_ctx *)arg;
	uint8_t rec[ZEPHCORE_CHUNKS_REC_MAX];

	for (uint32_t i = 0; i < c->records; i++) {
		if (fs_read(c->src, rec, c->rec_size) != (ssize_t)c->rec_size ||
		    fs_write(dst, rec, c->rec_size) != (ssize_t)c->rec_size) {
			return false;
		}
	}
	return true;
}

/* Writes records [first, end) of base into chunk idx. */
static bool copy_tail(const char *base, uint32_t idx, uint32_t first, uint32_t end,
		      size_t rec_size)
{
	char path[CHUNK_PATH_MAX];
	struct fs_file_t src;

	if (!zephcore_chunks_path(path, sizeof(path), base, idx)) {
		return false;
	}
	fs_file_t_init(&src);
	if (fs_open(&src, base, FS_O_READ) < 0) {
		return false;
	}
	struct copy_ctx c = { .src = &src, .records = end - first, .rec_size = rec_size };
	bool ok = fs_seek(&src, (off_t)first * (off_t)rec_size, FS_SEEK_SET) == 0 &&
		  zephcore_fs_atomic_write(path, copy_records, &c, "chunks");

	fs_close(&src);
	return ok;
}

static bool truncate_file(const char *path, off_t size)
{
	struct fs_file_t f;

	fs_file_t_init(&f);
	if (fs_open(&f, path, FS_O_WRITE) < 0) {
		return false;
	}
	int rc = fs_truncate(&f, size);
	int sync_rc = fs_sync(&f);

	fs_close(&f);
	return rc == 0 && sync_rc == 0;
}

static bool create_empty(const char *path)
{
	struct fs_file_t f;

	fs_file_t_init(&f);
	if (fs_open(&f, path, FS_O_CREATE | FS_O_WRITE) < 0) {
		return false;
	}
	return fs_close(&f) == 0;
}

bool zephcore_chunks_migrate(const char *base, size_t rec_size)
{
	char marker[CHUNK_PATH_MAX];

	if (!marker_path(marker, sizeof(marker), base)) {
		return false;
	}
	if (!zephcore_fs_exists(base)) {
		return zephcore_fs_remove(marker);
	}
	uint32_t k = records_per_chunk(base, rec_size);

	if (k == 0) {
		return false;
	}
	/* Chunks without a marker are older than base (written before a downgrade). */
	if (!zephcore_fs_exists(marker) &&
	    (!remove_from(base, 0) || !create_empty(marker))) {
		LOG_ERR("chunks: cannot start migrating %s", base);
		return false;
	}

	for (;;) {
		uint32_t m;

		if (!record_count(base, rec_size, &m)) {
			return false;
		}
		if (m == 0) {
			break;
		}
		uint32_t t = (m - 1) / k;

		if (!copy_tail(base, t, t * k, m, rec_size)) {
			LOG_ERR("chunks: migrating %s stopped at chunk %u", base, (unsigned)t);
			return false;
		}
		if (t == 0) {
			break;
		}
		if (!truncate_file(base, (off_t)t * k * (off_t)rec_size)) {
			LOG_ERR("chunks: truncating %s failed", base);
			return false;
		}
	}
	if (fs_unlink(base) < 0 || !zephcore_fs_remove(marker)) {
		return false;
	}
	LOG_INF("chunks: migrated %s", base);
	return true;
}

/* ── Load ──────────────────────────────────────────────────────────── */

/* Feeds the whole records of path to sink; *read counts them. False when the
 * sink stopped the load. */
static bool load_file(const char *path, size_t rec_size, zephcore_chunks_sink_t sink, void *ctx,
		      uint32_t *read)
{
	struct fs_file_t f;
	uint8_t rec[ZEPHCORE_CHUNKS_REC_MAX];

	*read = 0;
	fs_file_t_init(&f);
	if (fs_open(&f, path, FS_O_READ) < 0) {
		return true;
	}
	bool more = true;

	for (;;) {
		ssize_t n = fs_read(&f, rec, rec_size);

		if (n <= 0) {
			break;
		}
		if (n != (ssize_t)rec_size) {
			LOG_WRN("chunks: %s ends in a partial record", path);
			break;
		}
		(*read)++;
		if (!sink(ctx, rec)) {
			more = false;
			break;
		}
	}
	fs_close(&f);
	return more;
}

uint32_t zephcore_chunks_load(const char *base, size_t rec_size, zephcore_chunks_sink_t sink,
			      void *ctx)
{
	char path[CHUNK_PATH_MAX];
	uint32_t total = 0;
	uint32_t read;
	uint32_t first = 0;

	if (rec_size == 0 || rec_size > ZEPHCORE_CHUNKS_REC_MAX) {
		return 0;
	}
	if (zephcore_fs_exists(base)) {
		/* Migration in progress: base holds the head of the list, and the
		 * chunk its tail would go to, if present, repeats that tail. */
		if (!load_file(base, rec_size, sink, ctx, &read)) {
			return read;
		}
		total = read;
		if (!marker_path(path, sizeof(path), base) || !zephcore_fs_exists(path)) {
			return total;
		}
		uint32_t k = records_per_chunk(base, rec_size);

		if (k == 0) {
			return total;
		}
		first = read ? (read - 1) / k + 1 : 0;
	}
	for (uint32_t i = first;; i++) {
		if (!zephcore_chunks_path(path, sizeof(path), base, i) ||
		    !zephcore_fs_exists(path)) {
			break;
		}
		bool more = load_file(path, rec_size, sink, ctx, &read);

		total += read;
		if (!more) {
			break;
		}
	}
	return total;
}

/* ── Save ──────────────────────────────────────────────────────────── */

/* Pulls up to k records from next and compares them with the chunk at path.
 * *n is the number pulled; true if the chunk holds exactly those bytes. */
static bool chunk_matches(const char *path, uint32_t k, size_t rec_size,
			  zephcore_chunks_next_t next, void *ctx, uint32_t *pos, uint32_t *n)
{
	struct fs_file_t f;
	uint8_t rec[ZEPHCORE_CHUNKS_REC_MAX];
	uint8_t stored[ZEPHCORE_CHUNKS_REC_MAX];

	*n = 0;
	fs_file_t_init(&f);
	bool open = zephcore_fs_exists(path) && fs_open(&f, path, FS_O_READ) == 0;
	bool same = open;
	while (*n < k && next(ctx, pos, rec)) {
		(*n)++;
		if (same && (fs_read(&f, stored, rec_size) != (ssize_t)rec_size ||
			     memcmp(rec, stored, rec_size) != 0)) {
			same = false;
		}
	}
	if (open) {
		if (same && fs_read(&f, stored, 1) != 0) {
			same = false;
		}
		fs_close(&f);
	}
	return same;
}

struct write_ctx {
	zephcore_chunks_next_t next;
	void *ctx;
	uint32_t pos;
	uint32_t n;
	size_t rec_size;
};

static bool write_records(struct fs_file_t *dst, void *arg)
{
	struct write_ctx *w = (struct write_ctx *)arg;
	uint8_t rec[ZEPHCORE_CHUNKS_REC_MAX];

	for (uint32_t i = 0; i < w->n; i++) {
		if (!w->next(w->ctx, &w->pos, rec) ||
		    fs_write(dst, rec, w->rec_size) != (ssize_t)w->rec_size) {
			return false;
		}
	}
	return true;
}

bool zephcore_chunks_save(const char *base, size_t rec_size, zephcore_chunks_next_t next,
			  void *ctx, uint32_t *count, struct zephcore_chunks_step *step)
{
	char path[CHUNK_PATH_MAX];
	struct zephcore_chunks_step at = {0};

	*count = 0;
	if (step) {
		at = *step;
		*step = (struct zephcore_chunks_step){0};
	}
	if (at.idx == 0) {
		if (!zephcore_chunks_migrate(base, rec_size)) {
			return false;
		}
		at.k = records_per_chunk(base, rec_size);
		if (at.k == 0) {
			return false;
		}
	}
	uint32_t k = at.k;
	uint32_t pos = at.pos;
	uint32_t idx = at.idx;
	uint32_t total = idx * k;

	for (;; idx++) {
		uint32_t start = pos;
		uint32_t n;

		if (!zephcore_chunks_path(path, sizeof(path), base, idx)) {
			return false;
		}
		bool same = chunk_matches(path, k, rec_size, next, ctx, &pos, &n);

		if (n == 0) {
			break;
		}
		if (!same) {
			struct write_ctx w = {
				.next = next, .ctx = ctx, .pos = start, .n = n, .rec_size = rec_size,
			};

			if (!zephcore_fs_atomic_write(path, write_records, &w, "chunks")) {
				return false;
			}
		}
		if (step && n == k) {
			step->idx = idx + 1;
			step->pos = pos;
			step->k = k;
			return true;
		}
		total += n;
		if (n < k) {
			idx++;
			break;
		}
	}
	if (!remove_from(base, idx)) {
		return false;
	}
	*count = total;
	return true;
}

bool zephcore_chunks_remove_all(const char *base)
{
	char marker[CHUNK_PATH_MAX];

	return remove_from(base, 0) && zephcore_fs_remove(base) &&
	       marker_path(marker, sizeof(marker), base) && zephcore_fs_remove(marker);
}
