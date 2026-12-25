// ZephyrFsChunks on the pinned LittleFS: a 32 x 4 KB volume laid out like a
// companion's internal /lfs (GH #131).
#include "test.h"
#include "host_fs.h"
#include "ZephyrFsChunks.h"

#include <zephyr/fs/fs.h>

#include <array>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr size_t REC = 152;
constexpr const char *BASE = "/lfs/contacts3";
constexpr const char *MARKER = "/lfs/contacts3.mig";
using Rec = std::array<uint8_t, REC>;
using List = std::vector<Rec>;

Rec makeRec(uint32_t id, uint8_t gen = 0)
{
	Rec r;
	for (size_t i = 0; i < REC; i++) r[i] = (uint8_t)(id * 7u + i * 13u + gen * 31u);
	std::memcpy(r.data(), &id, sizeof(id));
	return r;
}

uint32_t idOf(const uint8_t *r)
{
	uint32_t id;
	std::memcpy(&id, r, sizeof(id));
	return id;
}

List makeList(uint32_t n, uint8_t gen = 0)
{
	List l;
	for (uint32_t i = 0; i < n; i++) l.push_back(makeRec(i, gen));
	return l;
}

std::string chunk(uint32_t idx)
{
	char buf[48];
	CHECK(zephcore_chunks_path(buf, sizeof(buf), BASE, idx));
	return buf;
}

bool exists(const std::string& path)
{
	fs_dirent ent;
	return fs_stat(path.c_str(), &ent) == 0;
}

size_t sizeOf(const std::string& path)
{
	fs_dirent ent;
	CHECK(fs_stat(path.c_str(), &ent) == 0);
	return ent.size;
}

bool writeBytes(const char *path, const uint8_t *data, size_t len)
{
	fs_file_t f;
	fs_file_t_init(&f);
	if (fs_open(&f, path, FS_O_CREATE | FS_O_WRITE) < 0) return false;
	bool ok = fs_write(&f, data, len) == (ssize_t)len;
	ok = fs_sync(&f) == 0 && ok;
	fs_close(&f);
	return ok;
}

void writeList(const char *path, const List& l)
{
	CHECK(writeBytes(path, l.empty() ? nullptr : l[0].data(), l.size() * REC));
}

// The other files of a companion /lfs: identity, prefs, channels, advert blobs.
void makeVolume()
{
	host_fs_format();
	const std::vector<uint8_t> fill(40 * 68, 0x5A);
	CHECK(writeBytes("/lfs/_main.id", fill.data(), 96));
	CHECK(writeBytes("/lfs/prefs.json", fill.data(), 1200));
	CHECK(writeBytes("/lfs/channels2", fill.data(), 40 * 68));
	std::vector<uint8_t> blobs(20 * 178, 0);
	CHECK(writeBytes("/lfs/adv_blobs", blobs.data(), blobs.size()));
}

unsigned long freeBlocks()
{
	struct fs_statvfs st;
	CHECK(fs_statvfs("/lfs", &st) == 0);
	return st.f_bfree;
}

bool keepAll(void *ctx, const uint8_t *rec)
{
	Rec r;
	std::memcpy(r.data(), rec, REC);
	static_cast<List *>(ctx)->push_back(r);
	return true;
}

// As CompanionMesh::onContactLoaded: a record whose key is already loaded is dropped.
bool keepFirst(void *ctx, const uint8_t *rec)
{
	auto *l = static_cast<List *>(ctx);
	for (const Rec& r : *l) if (idOf(r.data()) == idOf(rec)) return true;
	return keepAll(ctx, rec);
}

List load(bool dedupe = false)
{
	List l;
	zephcore_chunks_load(BASE, REC, dedupe ? keepFirst : keepAll, &l);
	return l;
}

bool nextRec(void *ctx, uint32_t *pos, uint8_t *rec)
{
	const List *l = static_cast<const List *>(ctx);
	if (*pos >= l->size()) return false;
	std::memcpy(rec, (*l)[*pos].data(), REC);
	(*pos)++;
	return true;
}

bool save(const List& l)
{
	uint32_t count = 0;
	bool ok = zephcore_chunks_save(BASE, REC, nextRec, const_cast<List *>(&l), &count, nullptr);
	return ok && count == l.size();
}

std::vector<uint8_t> snapshot()
{
	return std::vector<uint8_t>(host_fs_image(), host_fs_image() + host_fs_image_size());
}

void restore(const std::vector<uint8_t>& image)
{
	std::memcpy(host_fs_image(), image.data(), image.size());
	host_fs_remount();
}

// About 100 cut points spread over an operation of total program/erase steps.
long cutStep(long total) { return total / 100 > 0 ? total / 100 : 1; }

}  // namespace

TEST(chunks_fixture_issue_131, "UNIT-CHUNK-001", "Rewriting a 350-contact file in place fails on this volume (the bug)") {
	makeVolume();
	const List old = makeList(350);
	writeList(BASE, old);
	const List changed = makeList(350, 1);
	fs_file_t f;
	fs_file_t_init(&f);
	CHECK(fs_open(&f, BASE, FS_O_WRITE) == 0);
	bool ok = true;
	for (const Rec& r : changed) ok = ok && fs_write(&f, r.data(), REC) == (ssize_t)REC;
	ok = ok && fs_truncate(&f, changed.size() * REC) == 0;
	ok = fs_sync(&f) == 0 && ok;
	fs_close(&f);
	CHECK(!ok);
	host_fs_remount();
	CHECK(load() == old);
}

TEST(chunks_migrate_then_change, "UNIT-CHUNK-002", "350 migrated contacts keep their order; a later change survives a reboot") {
	makeVolume();
	List l = makeList(350);
	writeList(BASE, l);
	CHECK(zephcore_chunks_migrate(BASE, REC));
	CHECK(!exists(BASE));
	CHECK(!exists(MARKER));
	for (uint32_t i = 0; i < 13; i++) CHECK(sizeOf(chunk(i)) == 26 * REC);
	CHECK(sizeOf(chunk(13)) == 12 * REC);
	CHECK(!exists(chunk(14)));
	host_fs_remount();
	CHECK(load() == l);
	l[100] = makeRec(100, 9);
	CHECK(save(l));
	host_fs_remount();
	CHECK(load() == l);
}

TEST(chunks_save_writes_changed_only, "UNIT-CHUNK-003", "A save rewrites only the chunks whose bytes changed") {
	makeVolume();
	List l = makeList(350);
	long before = host_fs_ops();
	CHECK(save(l));
	long full = host_fs_ops() - before;
	before = host_fs_ops();
	CHECK(save(l));
	CHECK(host_fs_ops() == before);
	l[200] = makeRec(200, 3);
	before = host_fs_ops();
	CHECK(save(l));
	CHECK(host_fs_ops() - before < full / 5);
	host_fs_remount();
	CHECK(load() == l);
}

TEST(chunks_migrate_power_cut, "UNIT-CHUNK-004", "A power cut anywhere in a migration loses and repeats nothing") {
	makeVolume();
	const List l = makeList(350);
	writeList(BASE, l);
	const std::vector<uint8_t> image = snapshot();
	long before = host_fs_ops();
	CHECK(zephcore_chunks_migrate(BASE, REC));
	const long total = host_fs_ops() - before;
	for (long cut = 0; cut <= total; cut += cutStep(total)) {
		restore(image);
		host_fs_cut_after(cut);
		zephcore_chunks_migrate(BASE, REC);
		host_fs_remount();
		CHECK(load() == l);
		CHECK(zephcore_chunks_migrate(BASE, REC));
		host_fs_remount();
		CHECK(load() == l);
		CHECK(!exists(BASE));
		CHECK(!exists(MARKER));
	}
}

TEST(chunks_save_power_cut, "UNIT-CHUNK-005", "A power cut in a save after a delete keeps every remaining contact once") {
	makeVolume();
	const List l = makeList(350);
	CHECK(save(l));
	List after = l;
	after.erase(after.begin() + 3);
	const std::vector<uint8_t> image = snapshot();
	long before = host_fs_ops();
	CHECK(save(after));
	const long total = host_fs_ops() - before;
	for (long cut = 0; cut <= total; cut += cutStep(total)) {
		restore(image);
		host_fs_cut_after(cut);
		save(after);
		host_fs_remount();
		List got = load(true);
		for (size_t i = 0; i < got.size(); i++) {
			if (idOf(got[i].data()) == 3) {
				got.erase(got.begin() + (long)i);
				break;
			}
		}
		CHECK(got == after);
		CHECK(save(after));
		host_fs_remount();
		CHECK(load() == after);
	}
}

TEST(chunks_migrate_no_space, "UNIT-CHUNK-006", "No free block: the migration stops and nothing is lost; one free block is enough") {
	makeVolume();
	const List l = makeList(350);
	writeList(BASE, l);
	fs_file_t f;
	fs_file_t_init(&f);
	CHECK(fs_open(&f, "/lfs/filler", FS_O_CREATE | FS_O_WRITE) == 0);
	const std::vector<uint8_t> fill(512, 0xA5);
	while (fs_write(&f, fill.data(), fill.size()) == (ssize_t)fill.size() && fs_sync(&f) == 0) {}
	fs_close(&f);
	CHECK(freeBlocks() == 1);
	CHECK(writeBytes("/lfs/last", fill.data(), 100));
	CHECK(freeBlocks() == 0);
	CHECK(!zephcore_chunks_migrate(BASE, REC));
	host_fs_remount();
	CHECK(load() == l);
	CHECK(fs_unlink("/lfs/last") == 0);
	CHECK(freeBlocks() == 1);
	CHECK(zephcore_chunks_migrate(BASE, REC));
	host_fs_remount();
	CHECK(load() == l);
}

TEST(chunks_stale_after_downgrade, "UNIT-CHUNK-007", "Chunks older than a single contacts file are not mixed into it") {
	makeVolume();
	CHECK(save(makeList(60, 1)));
	const List older = makeList(30, 2);
	writeList(BASE, older);
	CHECK(load() == older);
	CHECK(zephcore_chunks_migrate(BASE, REC));
	host_fs_remount();
	CHECK(load() == older);
	CHECK(exists(chunk(1)));
	CHECK(!exists(chunk(2)));
}

TEST(chunks_shrink, "UNIT-CHUNK-008", "A shorter list removes the chunks past its end") {
	makeVolume();
	CHECK(save(makeList(350)));
	CHECK(save(makeList(20)));
	CHECK(exists(chunk(0)));
	CHECK(!exists(chunk(1)));
	CHECK(load() == makeList(20));
	CHECK(save(List{}));
	CHECK(!exists(chunk(0)));
	CHECK(load().empty());
}

TEST(chunks_save_in_steps, "UNIT-CHUNK-009", "A save in steps writes one chunk per call and copes with changes in between") {
	makeVolume();
	List l = makeList(350);
	long before = host_fs_ops();
	CHECK(save(l));
	const long full = host_fs_ops() - before;
	l.erase(l.begin() + 3);
	uint32_t fresh = 1000;
	int steps = 0;
	struct zephcore_chunks_step at = {};
	do {
		CHECK(++steps < 60);
		uint32_t count = 0;
		zephcore_chunks_step step = at;
		const std::vector<uint8_t> image = snapshot();
		before = host_fs_ops();
		CHECK(zephcore_chunks_save(BASE, REC, nextRec, &l, &count, &step));
		const long ops = host_fs_ops() - before;
		CHECK(ops < full / 5);
		// Cut the power inside this step: no stored contact is missing afterwards.
		for (long cut = 0; cut <= ops; cut += ops / 8 + 1) {
			restore(image);
			host_fs_cut_after(cut);
			step = at;
			zephcore_chunks_save(BASE, REC, nextRec, &l, &count, &step);
			host_fs_remount();
			const List got = load(true);
			for (const Rec& r : l) {
				bool found = idOf(r.data()) >= 1000;  // added since: may not be stored yet
				for (const Rec& g : got) found = found || idOf(g.data()) == idOf(r.data());
				CHECK(found);
			}
		}
		restore(image);
		CHECK(zephcore_chunks_save(BASE, REC, nextRec, &l, &count, &at));
		if (at.idx == 0) CHECK(count == l.size());
		const size_t size = l.size();
		// The list changes while the save is half done.
		if (steps == 4) l.erase(l.begin() + 10);    // in a chunk already written
		if (steps == 6) l.erase(l.begin() + 300);   // in one still to come
		if (steps == 7) l[0] = makeRec(0, 5), at = {};
		if (steps == 9) l.push_back(makeRec(fresh++));
		if (l.size() != size) at = {};
	} while (at.idx != 0 || steps < 10);
	CHECK(steps > 13);
	host_fs_remount();
	CHECK(load() == l);
}
