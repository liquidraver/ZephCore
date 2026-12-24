// helpers/compat/ZephyrFS.cpp on the pinned LittleFS: what the ACL and region
// files go through. A save replaces the file in one step.
#include "test.h"
#include "host_fs.h"
#include <ZephyrFS.h>

#include <string>
#include <vector>

namespace {

constexpr const char *NAME = "/acl";
using Bytes = std::vector<uint8_t>;

Bytes content(size_t len, uint8_t seed)
{
	Bytes b(len);
	for (size_t i = 0; i < len; i++) b[i] = (uint8_t)(seed + i * 7u);
	return b;
}

// In small pieces, as ClientACL::save() writes; stops at the first failure.
void save(ZephyrFS& fs, const Bytes& b)
{
	File f = fs.open(NAME, "w", true);
	if (!f) return;
	for (size_t i = 0; i < b.size(); i += 34) {
		size_t n = b.size() - i < 34 ? b.size() - i : 34;
		if (f.write(&b[i], n) != n) break;
	}
	f.close();
}

Bytes load(ZephyrFS& fs)
{
	File f = fs.open(NAME);
	Bytes b(16384);
	b.resize(f ? f.read(b.data(), b.size()) : 0);
	return b;
}

}  // namespace

TEST(zephyr_fs_replace, "UNIT-FS-001", "A save through the FILESYSTEM shim replaces the whole file, also with a shorter one, and leaves no temp file") {
	host_fs_format();
	ZephyrFS fs("/lfs");
	for (size_t len : {4352u, 136u, 0u, 5000u}) {
		save(fs, content(len, (uint8_t)len));
		CHECK(fs.exists(NAME));
		CHECK(!fs.exists("/acl.tmp"));
		host_fs_remount();
		CHECK(load(fs) == content(len, (uint8_t)len));
	}
}

TEST(zephyr_fs_power_cut, "UNIT-FS-002", "Power lost at any point of a save leaves the old file or the new one, whole, and the next save works") {
	const Bytes before = content(4352, 1), after = content(4488, 2);
	bool saw_old = false, saw_new = false;
	for (long cut = 0; !saw_new; cut++) {
		host_fs_format();
		ZephyrFS fs("/lfs");
		save(fs, before);
		host_fs_cut_after(cut);
		save(fs, after);
		host_fs_remount();
		Bytes now = load(fs);
		CHECK(now == before || now == after);
		(now == before ? saw_old : saw_new) = true;
		save(fs, after);
		CHECK(load(fs) == after);
		CHECK(!fs.exists("/acl.tmp"));
	}
	CHECK(saw_old);
}

TEST(zephyr_fs_full, "UNIT-FS-003", "A save that does not fit keeps the old file") {
	host_fs_format();
	ZephyrFS fs("/lfs");
	const Bytes before = content(4352, 1);
	save(fs, before);
	save(fs, content(HOST_FS_BLOCK_SIZE * HOST_FS_BLOCK_COUNT, 2));
	CHECK(load(fs) == before);
	CHECK(!fs.exists("/acl.tmp"));
}
