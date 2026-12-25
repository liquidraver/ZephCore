/*
 * SPDX-License-Identifier: MIT
 * ZephyrFsChunks - a list of fixed-size records kept as chunk files.
 *
 * The list stored at <base> lives in "<base>.000", "<base>.001", ..., each one
 * filesystem block of whole records (the last may be shorter). A save rewrites
 * only the chunks whose bytes changed, each through zephcore_fs_atomic_write(),
 * so it needs one free block instead of a second copy of the list. Chunks are
 * written front to back: a save cut by a power loss can leave a record in two
 * chunks, never in none, so the load sink drops a record it already holds.
 *
 * A single file at <base> (the previous format) is migrated from its tail, one
 * chunk at a time, truncating <base> after each one; "<base>.mig" marks that a
 * migration is under way. Design: docs/lld/09-storage-prefs.md.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Largest record the chunk store handles. */
#define ZEPHCORE_CHUNKS_REC_MAX 152

/* Copies the next record at or after *pos into rec and moves *pos past it;
 * false at the end of the list. Called again from a saved *pos to rewrite a
 * chunk, so it must yield the same records for the same positions. */
typedef bool (*zephcore_chunks_next_t)(void *ctx, uint32_t *pos, uint8_t *rec);

/* Takes one loaded record; false stops the load. */
typedef bool (*zephcore_chunks_sink_t)(void *ctx, const uint8_t *rec);

/* Where a save in steps goes on: the next chunk, its first record, and the
 * records per chunk. */
struct zephcore_chunks_step {
	uint32_t idx;
	uint32_t pos;
	uint32_t k;
};

/* Path of chunk idx of base. False if it does not fit cap. */
bool zephcore_chunks_path(char *buf, size_t cap, const char *base, uint32_t idx);

/* Converts a single file at base into chunks. True when base no longer exists. */
bool zephcore_chunks_migrate(const char *base, size_t rec_size);

/* Feeds every stored record to sink in list order, from the chunks and from a
 * migration still in progress. Returns the number of records read. */
uint32_t zephcore_chunks_load(const char *base, size_t rec_size, zephcore_chunks_sink_t sink,
			      void *ctx);

/* Stores the records next yields and removes the chunks past them. Finishes a
 * pending migration first. *count is the number of records stored. With step not
 * NULL the call goes on from there and ends after one chunk; step is zero
 * again once the list is stored. The caller zeroes it when the list changes. */
bool zephcore_chunks_save(const char *base, size_t rec_size, zephcore_chunks_next_t next,
			  void *ctx, uint32_t *count, struct zephcore_chunks_step *step);

/* Removes base, its chunks and its migration marker. */
bool zephcore_chunks_remove_all(const char *base);

#ifdef __cplusplus
}
#endif
