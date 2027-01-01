<!-- Published copy of the maintainer's working notes for this area; local bench details removed. -->
# LLD 09 — Storage & prefs

Status: **Done 2026-09-25** (Pass A + B). S9-01..S9-08 and S9-10 (`prefs.json`) implemented and verified (§15, §16); Wio findings §17.

## 1. Purpose and scope

Everything that persists a node's state across reboots:

| File | Lines | Role |
|---|---|---|
| `adapters/datastore/ZephyrDataStore.{h,cpp}` | 110 + 1435 | Companion store: identity, `new_prefs` (272 B), contacts, channels2, advert blob LRU, shutdown marker, /ext migration, first-boot helpers |
| `adapters/datastore/ZephyrFsChunks.{h,c}` | 59 + 393 | Contacts as block-sized chunk files: changed-chunk save, tail-first migration from a single `contacts3` (§29) |
| `app/RepeaterDataStore.{h,cpp}` | 61 + 503 | Repeater / room server / observer store under `/lfs/repeater/`: identity, `prefs` (311 B), a rooted `FILESYSTEM` for ClientACL/RegionMap |
| `adapters/datastore/ZephyrFsFormat.{h,c}` | 49 + 155 | Factory erase of every storage region (lfs, BLE-bond NVS, QSPI) + remount, shared by all roles; `zephcore_fs_mount_ext()`, the only way `/ext` comes up (§18) |
| `helpers/NodePrefs.h` | 476 | The one prefs struct, `initNodePrefs()`, `sanitizeNodePrefs()`, radio range constants |
| `helpers/compat/ZephyrFS.{h,cpp}`, `helpers/IdentityStore.h` | 52 + 112 + 14 | Arduino `FILESYSTEM`/`File` over Zephyr fs, for upstream-shaped code (ClientACL, RegionMap) |
| `helpers/boot_prefs.h` | ~70 | Apply LED/GPS prefs to hardware after load (every role; `enum boot_gps` says what the role uses the GPS for) |
| first-boot blocks in `src/main_companion.cpp` (~1019) and `src/server_main_common.cpp` (~668), `app/main_observer.cpp` (~311) | | Volume adoption policy per role |

BLE bonds are not ours: the Zephyr settings subsystem stores them (NVS in `storage_partition` on nRF52 and ESP32, the file backend at `/lfs/settings` elsewhere: nRF54L, MG24). Only the factory erase and one first-boot heuristic touch them.

Out of scope: ClientACL / RegionMap / TransportKeyStore file formats (slice 7, upstream-shaped), the companion offline queue (RAM only).

## 2. Arduino mapping

| ZephCore | Upstream | State |
|---|---|---|
| `ZephyrDataStore` | `examples/companion_radio/DataStore.{h,cpp}` | Same public surface (`DataStoreHost`, load/save contacts/channels, blobs, identity, prefs, `formatFileSystem`, storage stats). Different implementation: Zephyr fs calls, atomic replace, /ext migration, first-boot helpers. Not upstream-shaped. |
| contact record (152 B) | `contacts3` record | Same record bytes. Stored as chunk files `contacts3.NNN`, not upstream's single `contacts3` (§29); a UF2 move between the two firmwares formats the volume anyway. |
| channels2 (68 B/record), adv_blobs `BlobRec` | same | **Byte-identical** layouts. |
| `/lfs/new_prefs` | upstream wrote `/new_prefs` until PR #2982; now writes `/prefs.json` (`ConfigSerializer`) and reads `new_prefs` only to migrate | Deliberately not followed (decision 2026-07-30, `UPSTREAM_TRACKER.md` Deferred). Offsets 0-92 match upstream's old layout; **from 93 they diverge**: upstream `default_scope_name` at 93, ours at 96 (93 = leds_disabled, 94-95 reserved). |
| `RepeaterDataStore::load/savePrefs` | `CommonCLI::loadPrefsInt/savePrefs` | Same field order to offset ~290 (incl. the 25-byte bridge block, read and discarded); ZephCore tail to 311. |
| identity `pub‖prv` | `IdentityStore` `_main.id` | Same content; ZephCore adds the pub/prv coherence check, recovery and `.bad` parking. |
| `deleteBlobByKey` no-op | nRF52 upstream no-op | Same. |

## 3. Interfaces

- **Companion:** `ZephyrDataStore` (static `mount()`, then `begin()`), `DataStoreHost` callbacks implemented by `CompanionMesh`. Contacts are saved lazily from the housekeeping tick (slice 7b).
- **Servers:** `RepeaterDataStore` passed to `role.begin()`; `getFS()` hands a rooted `FILESYSTEM` to the upstream-shaped ACL and region code.
- **Both:** `zephcore_fs_format_all()` for a factory reset or a foreign volume.
- **`/ext`:** `zephcore_fs_mount_ext()` (idempotent) initialises the deferred QSPI flash and mounts it. Called by `ZephyrDataStore::mount()` and by the format path; servers otherwise never touch `/ext`.

## 4. Execution context

Every store call runs on the mesh main thread: CLI and companion commands, housekeeping (lazy contact flush), UI actions (`ui_mesh_actions.cpp` defers each save to the mesh thread), and the low-battery shutdown marker (`ui_auto_shutdown_check()` runs from the companion housekeeping). The only other writer to the same volume is the BT settings backend on nRF54L/MG24 (`/lfs/settings`), serialized by the littlefs mount lock.

## 5. On-disk formats

Byte maps: the maintainer's notes (both prefs layouts, kept in sync with the code). Power-loss behaviour:

| File | Write | Notes |
|---|---|---|
| identity, prefs (both roles), channels2, ACL, regions2 (§31), shutdown marker | `.tmp` + `fs_sync` + `fs_rename` | |
| contacts `contacts3.NNN` (/lfs or /ext) | changed chunks only, each `.tmp` + `fs_sync` + `fs_rename` | One free block per save; the list as a whole is not atomic (§29). |
| adv_blobs | in place, fixed-size records | |

## 9. Invariants

1. The two legacy binary prefs files are frozen at 272 bytes (companion) and 311 bytes (server): field order is
   positional and permanent, and since `prefs.json` (§16) nothing is added to them. A new setting is a `prefs.json`
   key only (§22). The APC reserved bytes stay.
2. A loader never trusts flash: `sanitizeNodePrefs()` runs after every load, and radio params outside `ZC_RADIO_*` fall back to defaults.
3. A setter never accepts what the loader will discard (the `ZC_RADIO_*` single definition).
4. The roles never share a volume: a server booting onto a companion volume formats it and vice versa.
5. Identity is never silently overwritten: an incoherent key file is parked as `.bad` before a new identity is generated.
6. The `/ext` flash is never probed at boot and `/ext` is never automounted (`boards/common/qspi-ext.dtsi`); it comes up only through `zephcore_fs_mount_ext()`. Board files do not set `zephyr,deferred-init` or `t-exit-dpd` on `qspi_flash` themselves.

## 10. Known debt (found in this pass)

- **D1 (bug): server prefs/identity can commit a short file.** `RepeaterDataStore::savePrefs` never checks its ~50 `fs_write` results, then syncs and renames. On `-ENOSPC` mid-write a truncated prefs file replaces the good one; the next boot loads the head of the file and defaults for the rest (or garbage radio params → defaults). `saveIdentity` checks its single write. The companion's writer checks every write.
- **D2 (bug): companion loader pre-clamps defeat `sanitizeNodePrefs()`.** `loadPrefs` forces an out-of-range `cad_auto` to 0 before sanitize runs, whose fallback was deliberately changed to 1 ("must be the initNodePrefs() default"). Result: a corrupt byte turns adaptive CAD off. The other pre-clamps (`rx_duty_cycle`, `meshtimesync`, `v_contact_enabled`, `cad_offset`, `probe_interval`, `cad_busycap`, `adc_multiplier`) only duplicate sanitize.
- **D3: the server store stamps repeater defaults on every server role.** `RepeaterDataStore::loadPrefs`'s no-file branch re-runs `initNodePrefs()`, sets name "Repeater", location policy, loop detection and the 48 h GPS interval, and saves. The role constructors' own defaults are thrown away: a fresh room server stores `disable_fwd = 0` (its constructor sets 1; harmless only because our room's `allowPacketForward()` returns false unconditionally, and `get repeat` then reads "on"), and a fresh observer loses its constructor values. Workarounds exist for it: the observer probes for the prefs file itself before loading (`ObserverMesh.cpp:62`), and both `server_main_common` and `main_observer` treat the name "Repeater" as unset.
- **D4: duplicated storage primitives.** Atomic temp+sync+rename exists three times (`atomicWriteTempFile`, and inline in `RepeaterDataStore::saveIdentity` and `::savePrefs`; `copyFile` has a fourth near-copy). Identity load/recover/park exists twice. `is_mounted()` exists twice, and the `ZephyrFsFormat.c` copy uses `fs_statvfs()`, which logs "mount point not found" at ERR — the exact noise `ZephyrDataStore`'s copy was rewritten to avoid.
- **D5: the companion prefs loader is 330 lines for a 272-byte file.** Every field after offset 91 has an explicit "absent → default" branch, and every one of those defaults equals `initNodePrefs()`, which the only caller always runs first (`main_companion.cpp:1069`). Upstream and `RepeaterDataStore` read sequentially and let a short file keep the caller's defaults.
- **D6: companion first-boot policy lives in `main_companion.cpp`** (init marker, "Arduino prefs" detection, NVS-only erase), while the servers keep theirs in the store (`hasRoleData()`). Two mechanisms for one question: "is this volume ours?"
- **D7: stale facts in comments.** `RepeaterDataStore.h`: "301 B here, 163 B there" (311 / 272). `savePrefs`: "Total: 174 bytes" (272). Server upgrade log: "-> 297 bytes". `prefsLookLikeArduino()`: "Arduino's layout omits node_lat/node_lon" — upstream has stored them at offset 40/48 since 2025-02 (`f9fa913d`/`eb7fec6f`), so a real Arduino `new_prefs` parses correctly to offset 92 and the detector only fires on implausible radio params (which `loadPrefs` also checks).
- **D8 (low): `/lfs/settings` means two things.** `hasOldSettingsFile()` reads it as "pre-1.16.2 nRF52 upgrade, erase NVS", but on nRF54L/MG24 it is the live bond store. Only evaluated on a volume without the `_zc_init` marker, so it cannot hit a node that has booted this firmware once.

## 11. Simplification candidates

| # | Change | Effect | Risk / proof |
|---|---|---|---|
| S9-01 | **Fix D1**: the server store writes prefs and identity through the shared atomic writer (S9-02), which checks every write and never renames a short file. | Bug fix. | Host test with a failing-write stub; bench: save/reboot/readback goldens. |
| S9-02 | **One atomic-write helper** `adapters/datastore/zc_fs_atomic.{h,c}` (`zc_fs_atomic_write(path, writer, ctx)`, `zc_fs_atomic_replace(path, buf, len)`), plus the non-logging `zc_fs_is_mounted()`. Used by both stores, `copyFile` and `ZephyrFsFormat.c`. | −~120 lines, one power-loss implementation. Fixes the ERR log in the format path (D4). | Pure move except D1/D4 fixes. |
| S9-03 | **One identity loader**: `zc_identity_load(path, id)` / `zc_identity_save(path, id)` (read → recover → park `.bad`), used by both stores. | −~60 lines. | Same messages and behaviour; bench boot of all roles. |
| S9-04 | **Prefs codecs out of the stores**: `helpers/PrefsCodec.{h,cpp}`, Zephyr-free: `companionPrefsEncode/Decode` and `serverPrefsEncode/Decode` over a byte buffer. Stores become read-file → decode / encode → atomic write. **Pinned first by host tests against today's code** (golden byte vectors for both layouts: full file, every historical short length, garbage radio params, LEDS magic). | Formats become testable on the host; stores shrink to plumbing. | Pure move; the golden vectors are generated from the current code before the move and must pass unchanged after. |
| S9-05 | **Simplify the companion decoder** (after S9-04): sequential field reads, a short file keeps the caller's `initNodePrefs()` defaults, `sanitizeNodePrefs()` is the only validator. Removes the D2 pre-clamps (fixing `cad_auto`) and the D5 absent-field branches. | ~330 → ~110 lines. | Host golden vectors unchanged except the `cad_auto` corrupt-byte case (1 instead of 0). |
| S9-06 | **Fix D3**: the server no-file branch saves the caller's prefs as they are. The one default only it set, the 48 h GPS interval, moves into the repeater and room constructors (observer: already its own). Delete the observer's prefs-file probe. Keep the "Repeater" name check in both mains for deployed units whose stored name is still "Repeater". | Fresh room server stores `disable_fwd = 1`; fresh observer keeps its constructor values. Deployed nodes: no change (they have a prefs file). | Bench: factory-reset each server role, compare `get` output with the constructor's intent. |
| S9-07 | **Companion volume policy into the store**: `ZephyrDataStore::adoptVolume()` holds the marker / foreign-volume / NVS-only logic now inline in `main_companion.cpp`; rename `prefsLookLikeArduino()` → `prefsRadioImplausible()` and fix its comment (D7). | Main shows intent; one place per store owns "is this volume ours". | Pure move. |
| S9-08 | **Comment and stale-number fixes** (D7), `D8` noted in the code where `hasOldSettingsFile()` is used. | Docs only. | Image-identical. |
| S9-09 | *(decision, recommend no)* Rewrite `ZephyrDataStore` in upstream `DataStore` shape over the compat `FILESYSTEM`. | Diffable against upstream. | Upstream's `DataStore` is mid-migration to `prefs.json` (deferred); our atomic writes, /ext migration and first-boot policy would be a large fence around a moving target. Revisit with `ConfigSerializer`. |

Order: S9-04 (tests first) → S9-02/03 → S9-01, S9-05, S9-06 → S9-07/08.

## 12. Verification plan

- Host (WSL, `tests/run.py`): new `tests/unit/prefs_codec_tests.cpp` — golden vectors captured from the current code **before** S9-04; round trips; each historical file length (companion 90..272, server 290..311); failing-writer stub for S9-01.
- Build matrix (`role_builds.sh`): 10 roles, warnings unchanged; S9-02/03/07/08 compared function by function where they claim to be moves.
- Bench:
  - T1000-E companion: CLI golden 150 lines + protocol golden 133 steps, reboot, same again (prefs persist).
  - XIAO S3: /ext absent path; contacts save/load.
  - RAK4631: repeater prefs survive reboot, then a factory reset of repeater and room server (S9-06).
  - Power-cut test is not automatable here; atomic behaviour is unchanged by S9-02 (same calls, same order).

## 13. Open questions for the architect

1. S9-06 changes what a **factory-fresh** room server and observer store (their own constructor defaults instead of the repeater's). Deployed nodes are unaffected. OK?
2. S9-05 changes one corrupt-byte outcome: `cad_auto` falls back to ON (the documented default) instead of OFF. OK?
3. S9-09: confirm we stay off upstream's `prefs.json` for now (recorded as deferred on 2026-07-30).
4. D8: leave `/lfs/settings` heuristic as is (first boot only), or restrict it to nRF52 builds?

## 14. Re-evaluation: upstream `prefs.json` (`ConfigSerializer`), 2026-09-25

The architect asked for this before any change (§13 q3).

**What changed since the 2026-07-30 deferral.** Its re-check trigger was "the on-disk JSON shape stops changing for a full review range, or upstream ships a release on it." Upstream shipped it: **companion/repeater/room-server v1.17.0 (2026-08-09) and v1.17.1 (2026-08-14)** carry `ConfigSerializer`, and every role now writes `/prefs.json` and reads its binary file (`/new_prefs`, `/com_prefs`) only once, to migrate. The serializer itself is small (`ConfigSerializer.{h,cpp}` 76 + 335 lines, `DynamicConfigSerializer` 23 + 97 for a per-variant `custom` blob) and has unit tests (`test/test_config_serializer` 319 lines, `test/test_companion_node_prefs` 83). Commits since the release are additions and fixes (wifi keys, empty-object and digit-in-key parser fixes, `agc_int` widened), not reshapes. Unknown keys are ignored on load (upstream test at `test_config_serializer.cpp:178`), so extra keys are safe in both directions.

**What it would take here.**
- Port `ConfigSerializer.{h,cpp}` verbatim as Shared files (`helpers/`; our compat already has `Arduino.h` and `Stream`), and its tests into `tests/unit/`.
- Keep ZephCore's single `NodePrefs` struct. Add two `structure()` mappings over it that use **upstream's key trees exactly** for the shared fields: the companion tree (`name`, `lat`, `lon`, `radio{freq,bw,sf,cr,tx,af,rxgain,fem_rxgain,hash_mode,multi_ack,…}`, `gps{en,int,adv_loc}`, `repeat{disable}`, `comp{auto_max,defs_nm,defs_key,pin,buzz_q,auto_add,man_add,tel_*,tz_offset}`, `wifi{ssid,pwd,enabled}`) and the server tree (`radio{…}`, `gps{…}`, `power{adc_mult,pwr_sav_en}`, `repeat{disable,f_max,f_max_uns,f_max_adv,loop}`, `room{rd_only}`, plus name, passwords, owner info). ZephCore-only fields (~25: duty cycle, adaptive CAD, v-contact, auto-shutdown, display and LED modes, backoff, extra SFs, `ble_disabled`, ...) go in one `"zc": {…}` object.
- Migration on first boot of the new firmware: `prefs.json` present → load it; else read the legacy binary file through the S9-04 codec, then write `prefs.json`. **The legacy file is kept** (as upstream does), so downgrading still boots with the settings as they were at the upgrade. If `prefs.json` fails to parse, fall back to the legacy file, then to defaults.
- Writes keep our atomic replace (upstream's `remove` + `write` is not power-safe); that stays fenced `// ZEPHCORE:`.
- The positional hazards go away for every future field: no reserved APC bytes, no LEDS magic, no "append only, never reorder".

**What it costs.** One migration on every deployed node's first boot, touching radio parameters, name and passwords: the risk is concentrated there, and the golden-vector tests of S9-04 are what make it safe (legacy file → struct → JSON → struct, field-for-field equal, for every historical file length of both layouts). About 3-4 KB flash; a ~300-byte parse context on the stack of the saving thread (main: 6144, peak 3.8 KB, so fine). The prefs file grows from 272/311 bytes to ~1-2 KB of text; /lfs is 128 KB.

**What it buys.** Upstream prefs additions port as one `def()` line instead of a new binary offset in two layouts (upstream has no binary layout to copy any more). Our prefs become self-describing and tolerant of fields being added or dropped. The serializer and its tests are shared code we can diff. It does **not** buy cross-firmware prefs portability in practice: Arduino's filesystems do not line up with ours (nRF52 Adafruit InternalFS sits at a different offset, ESP32 Arduino uses SPIFFS), so a node switching firmware starts from a formatted volume either way.

**Keeping the legacy file (architect asked 2026-09-25).** LittleFS keeps only files of up to 64 bytes inline (`cache-size = <0x40>`, `boards/common/filesystem.dtsi`), so each prefs file occupies one 4 KB erase block. After the port `prefs.json` takes one block and the kept legacy file keeps its own: net **+1 block (4 KB)**; the `.tmp` block of the atomic write is transient and exists today. Worst case is an nRF52 companion without external flash (`/lfs` 128 KB = 32 blocks) holding 350 contacts: about 14 blocks of contacts, 4 of channels, advert blobs, identity and prefs, and 2 of filesystem metadata, so ~20 of 32 today and ~21 with the legacy file kept. ESP32 (`/lfs` 384 KB on the XIAO) and boards with `/ext` have far more room. Deleting it would turn a downgrade into a boot on default prefs (radio preset, name, passwords), so it stays; removing it a few releases later is an option.

**Decision (architect, 2026-09-25): adopt as S9-10, after S9-01..08.**

**Recommendation: adopt, as a separate step after S9-01..08.** The S9-04/S9-05 codecs become the permanent legacy-migration readers, so nothing in the approved plan is wasted. Proposed as **S9-10**, with its own verification: host tests (ported upstream serializer tests + migration golden vectors), then a bench upgrade of a companion (T1000-E) and a repeater with real legacy prefs, checking every `get` value and radio setting before and after, then a downgrade boot.

## 15. Pass B log, S9-01..S9-08 (2026-09-25)

| # | Done |
|---|---|
| S9-04 | `helpers/PrefsCodec.{h,cpp}`: `companionPrefsEncode/Decode` (272 B), `serverPrefsEncode/Decode` (311 B), Zephyr-free. Moved statement for statement first; one deliberate difference: the companion decoder no longer reads `autoadd_config` from byte 90 of a 90-byte file (the old code read an uninitialised stack byte there). Host tests `tests/unit/prefs_codec_tests.cpp` UNIT-PREFS-001..009 pin both layouts against an offset table written independently of the codec (every field, pads, the LEDS magic byte, every field-boundary file length, the rejects, corrupt bytes, implausible radio params). |
| S9-02 | `adapters/datastore/ZephyrFsUtil.{h,c}`: `zephcore_fs_is_mounted` (fs_readmount, no log), `_exists`, `_remove` (idempotent), `_read_file`, `_atomic_write(path, writer)`, `_atomic_replace(path, buf)`. Used by both stores, `copyFile` and `ZephyrFsFormat.c` (whose `fs_statvfs` probe logged ERR). |
| S9-03 | `adapters/datastore/IdentityFile.{h,cpp}`: `zephcore_identity_load/save`. The companion now also parks a too-short key file as `.bad` before regenerating (it used to overwrite it), and probes before opening (no ERR log on first boot). |
| S9-01 | Server prefs and identity are written through `zephcore_fs_atomic_replace`, which checks the whole write before the rename. |
| S9-05 | Companion codec rewritten as two field lists (read/write whole fields; a field past the end keeps the caller's `initNodePrefs()` default; `sanitizeNodePrefs()` the only validator). The pre-clamps are gone, so a corrupt `cad_auto` now falls back to ON. |
| S9-06 | The server store's no-file branch saves the caller's prefs. The 48 h GPS interval moved into the repeater and room constructors (the observer runs no GPS). The observer's prefs-file probe and re-apply are deleted. The "Repeater" name checks stay for deployed units. |
| S9-07 | `ZephyrDataStore::adoptVolume()` holds the companion first-boot policy (was inline in `main_companion.cpp`); `prefsLookLikeArduino()` → `prefsRadioImplausible()` with a corrected comment; the helpers are private; `factoryReset()` returns bool and the CLI `erase` calls it. |
| S9-08 | Stale sizes and serializer references fixed (`RepeaterDataStore.h`, `NodePrefs.h`, upgrade log) corrected (311 / 272 B, codec is the source of truth). |

Size: `ZephyrDataStore.cpp` 1435 → 808 lines; `RepeaterDataStore.cpp` 503 → ~290; `PrefsCodec.cpp` 375 (both layouts); the companion prefs loader went from ~330 lines to ~80.

**Verification.**
- Host (WSL, `--sanitize`): 98/98 pass. The run first exposed that the host suite had not built since slice 7b (`include/mesh/Utils.h` includes `Stream.h`); fixed by adding `helpers/compat` to its include path. The three slice-3 "known failures" (UNIT-DISPATCH-002/016, UNIT-SYNC-013) pass now.
- Build matrix `post9a`: 10/10 OK, warnings unchanged, RAM identical; flash −230..−560 B on companions, +16..+100 B on servers.
- T1000-E (companion): prefs file written by the old code, loaded by the new: CLI golden 0/150, protocol golden 1/133 (`sync_drain`: a queued message lost to the reboot, RAM queue). After a reboot on prefs written by the new encoder: CLI 0/150, protocol 0/133; buzzer (user setting), name and bench radio preset intact.
- Server roles: host-tested codec + builds; the bench check (factory-fresh repeater, then an upgrade) runs with S9-10's migration test on the XIAO.

## 16. Pass B log, S9-10 `prefs.json` (2026-09-25)

- `helpers/ConfigSerializer.{h,cpp}`: upstream (origin/dev `c423dece`) verbatim, `<Utils.h>` → `<mesh/Utils.h>`; Shared list in `.editorconfig` and CLAUDE.md. Compat `Print` gained Arduino's numeric `print()` overloads, the float one digit for digit as Arduino's `printFloat`.
- `helpers/PrefsJson.{h,cpp}`: two `structure()` trees over ZephCore's single `NodePrefs`. Companion: upstream companion keys (`repeat.disable` = !`client_repeat`); servers: upstream `CommonCLI` keys; ZephCore fields under `zc`. Not written: `cad`, `agc_int`, `fem_txgain`, `bridge`, `custom`, `vibe_q` (no such setting here). APC reserved bytes dropped. Load goes into a copy (a parse error leaves prefs untouched), then radio plausibility + `sanitizeNodePrefs()`.
- `adapters/datastore/FsStream.h` (buffered reader, write-checking writer), `PrefsFile.{h,cpp}` (load/save a `prefs.json`, atomic). Stores: `prefs.json` first; else the legacy file through `PrefsCodec`, then `prefs.json` written, legacy kept; else defaults. The server's two legacy-era migrations (short-file upgrade, 300 s → 48 h GPS) now run only on legacy files, which also ends the "a deliberate 300 s repeater GPS duty is rewritten each boot" wart. Volume checks count `prefs.json`.
- Legacy file kept: +1 LittleFS block (§14).

**Verification.**
- Host: 105/105 (UNIT-PJSON-001..007: both round trips, an upstream-v1.17-shaped companion file with keys we do not use, parse errors, escaped/UTF-8 strings, 13 frequencies × 10 bandwidths exact through the 4-decimal float encoding, implausible radio).
- Build matrix `post9b`: 10/10, warnings and RAM unchanged; flash +5.2 KB nRF, +0.7 KB ESP32.
- T1000-E companion: legacy → JSON migration CLI 0/150, protocol 0/133; a value set under JSON survives reboot; downgrade to the pre-JSON image boots on the kept legacy file (CLI 0/150); re-upgrade 0/150.
- T1000-E servers: a legacy-writing repeater (scratch copy with the pre-S9 store, bench preset compiled in) with ~20 non-default values → JSON repeater: text-CLI golden 0/148, again after reboot. Fresh room server (S9-06): `repeat off`, `Room-XXXX`, GPS 48 h, loop off. Then back to companion with its key re-imported (pub `<node id>…`), name and bench radio restored.
- Wio Tracker L1 (the architect's daily driver, 350 contacts, 9 channels): old local build → JSON + MEM_STATS image: CLI golden 1/150 (`get mem`, stats build only), protocol 0/133, 350 contacts and 9 channels intact. `mem_load noadd` (fresh pairing, bonded reconnects, BLE protocol golden, sign 8 KB, key export/import, flood advert, 350-contact BLE dump): main peak **3960/6144** (T1000-E 3008), BT RX WQ 1256/2048, heap 1028/2048.


## 17. Found while verifying on the Wio Tracker L1 (2026-09-25)

Not storage bugs, but found by this slice's hardware test (the architect played the Doom easter egg on the Wio; it rebooted). Diagnosed with a scratch diagnostic image whose fatal handler kept `{reason, pc, lr, thread}` in `__noinit` RAM across the reboot and a CLI `get crash` read it back (scratch only, a local tree; not in the tree).

- **Doom view vectors decayed** (`helpers/ui/doom_game.c`): the turn used `cos = 1 - ROT/8`, a matrix of scale ~0.993, plus `fp_mul` truncation, so `|dir|` halved in ~1.3 full turns and collapsed after ~10. Walls read ever farther ("the map stretches for kilometres"), then `1/ray_dir` overflowed int32 and a zero wall height hit `/ line_height` in the texture row: usage fault DIV_0 (reason 30) on the system work queue, cold reboot. Fix: `rotate_view()` (small-angle cosine, renormalise `dir` to unit length with an integer sqrt, rebuild `plane` perpendicular at 2/3), DDA step capped at 1024 tiles, `line_height >= 1`. Simulated: 20,000 random turn ticks keep `|dir|` within 1.8e-5.
- **L1 demon inside a wall**: spawned at (12,4), a wall tile (`level_1` row 4 col 12 = 3); line of sight never reached it, so it could not be shot and the portal never opened. Now (11,4), mirroring the imp. A script checked every spawn against its map.
- **No way out of Doom after a minute**: game input bypasses the UI's key path, so the 60 s idle lock engaged mid-game and the exit key (user button tap = `KEY_1`) went to the lock screen. The Doom UI tick now refreshes the lock timer and display auto-off. The user button no longer also fires (`INPUT_KEY_0` removed from fire; joystick press fires).
- **Boss barely visible on L2** (open): sprites now have a brightness floor (7/16 dither cells) instead of the wall fade's 1/16 past 8 tiles; the architect reports it is still barely visible and flickering. Deferred to a separate session.
- **`get mem` (MEM_STATS builds) asserted the BLE controller**: `k_thread_foreach()` runs the callback under the thread-list spinlock (interrupts off) and the callback scans a whole stack for its high-water mark, a few hundred µs on nRF52. Polling it every 3 s while advertising tripped `LL_ASSERT_ERR(!radio_is_ready())` in `lll_adv.c` ("Radio ISR latency"; `BT_CTLR_ASSERT_OPTIMIZE_FOR_SIZE` makes it a `udf`: reason 36 UNDEFINED_INSTRUCTION). Fix: `k_thread_foreach_unlocked()`. Debug/diagnostic builds only; release never had the command.
- **Stacks on the Wio** (display + joystick UI, 350 contacts): main 3960/6144 under `mem_load noadd` and through Doom and menu use; sysworkq 768/4096. R2's 6 KB companion main stack holds.

## 18. `/ext` on a cold rail (2026-09-27)

**Report.** ThinkNode M1, UF2 update to 1.17.5: contacts and channels gone, prefs and identity intact, new contacts accumulating. Normal reboots had never lost anything.

**Cause.** The QSPI flash sits behind a GPIO-switched rail (M1: P0.12 `pwr_enable`, a boot-on fixed regulator pinned to init priority 30). `nordic,qspi-nor` probed at 41 with a JEDEC compare, a few init steps and no settling time after the rail. A warm reboot leaves the rail charged; after a UF2 update the rail was off for the whole bootloader session, the flash did not answer, the driver failed, and automount of `/ext` failed with it. `ZephyrDataStore::mount()` then fell back to `/lfs` (empty contacts, default channels). Nothing was formatted: a failed device stops at `flash_area_open()` → `-ENODEV`, before littlefs' auto-format. On the next boot that mounts `/ext`, `migrateToExternalFS()` keeps `/ext/contacts3` and deletes the `/lfs` copy, so the old list returns and anything saved during the fallback is lost. Same mechanism as the MeshTracker X1 (2026-08-11, `daeff6d`), which had been fixed for that board only.

**Fix.**
- `qspi-ext.dtsi` (included by all 8 `/ext` boards) sets `zephyr,deferred-init` and `t-exit-dpd = <50000>` on `&qspi_flash` and drops `automount` from `qspi_lfs`. Per-board `t-exit-dpd` (30/35/50 µs) removed; `t-enter-dpd` stays per board.
- `zephcore_fs_mount_ext()` in `ZephyrFsFormat.c`: `device_init()` on the flash if not ready (`-EALREADY` once tried), then `fs_mount()`. Replaces the X1-only retry block in `ZephyrDataStore::mount()`. `zephcore_fs_format_all()` initialises the flash before flattening its partition, so a repeater factory reset still erases `/ext`.
- `qspi_probe.c` skips an uninitialised flash (bit-banging its pins would break the later init).
- **2026-10-22 (Zephyr `b70dbaf045e`):** the kernel no longer marks a device initialised when its init fails
  (`339674057df`). `zephcore_fs_mount_ext()` / `ext_flash_init()` therefore retry a failed flash init on the next
  mount or format instead of getting `-EALREADY`, which suits a cold rail. `qspi_probe.c` now reads "never ran" as
  `!initialized && init_res == 0` and "ran and failed" as `init_res != 0`; with the old test alone the RDID
  diagnostic would have been skipped for every failed flash. Code change in the probe only (built in the X1
  `bringup.conf`, the one config that enables it); comment fixes in `ZephyrEnvSensors.cpp` and the X1 DTS.
- X1: its own `deferred-init` and `CONFIG_NORDIC_QSPI_NOR_INIT_PRIORITY=80` removed (dead). Its 100 ms `flash-power` `startup-delay-us` kept (see below).

**Also found.** Zephyr `3b4821f1ba6` (in the pin since 1.17.5) makes `regulator_fixed_init()` sleep `startup-delay-us` for a `regulator-boot-on` rail; before, that delay was skipped. The "inert" comments on 16 regulators in 11 board files were rewritten. Boot now really pays those delays (X1 105 ms, T096 21 ms, most others 5-10 ms).

**Verification.** Builds: M1 (companion, repeater), X1, Wio L1, Wio L1 1W, T-Echo, T-Impulse Plus, SenseCAP Solar, XIAO nRF52840 repeater; CMake-only for the 7 comment-only boards. Generated X1 DTS checked by hand. Not yet on hardware: bench Wio L1 cold boot with a debug build (`/ext flash init: rc=0 ready=1`, `/ext mounted`, contacts intact); ideally a UF2 update on an M1.

**Open.**
- The fallback is still silent: the user sees an empty contact list, not an error. Options: refuse to fall back on a board that has `qspi_lfs` (contacts unavailable until reboot), or tell the app.
- Recovery deletes what was saved during the fallback. Merging `/lfs` contacts into `/ext` instead of deleting them would keep them.
- Servers never initialise the flash now (unless factory-reset): its pins stay at reset state and the part in standby. Previously the driver configured the pins at boot and also left it in standby (nothing suspends it, LLD 13 item 2). Not measured.

## 19. `/ext` powered down on roles that do not use it (2026-10-06, 1.17.7)

§18 made the `/ext` flash `zephyr,deferred-init` and dropped `automount`. Only `ZephyrDataStore` (companion) mounts
`/ext`, so from 1.17.6 a repeater, room server or observer never initialised the part except on a first-boot format,
and its six QSPI pads stayed unconfigured (PIN_CNF 0x2: input, buffer off, no pull). On a Wio Tracker L1 repeater CS#
(P0.25) sampled low every time, i.e. the part sat selected; on a companion, and on a repeater's formatting boot, CS#
and IO3 are driven high. 1.17.4 automounted `/ext` on every role. Found from a report of a XIAO nRF52840 repeater
drawing ~4 mA more on 1.17.6 than on 1.17.4 (Kimotu); whether this accounts for it is not confirmed, the current was
never measured here.

`zephcore_fs_ext_power_down()` (`ZephyrFsFormat.c`), called from `RepeaterDataStore::begin()`: unmount `/ext` if a
format left it mounted, `device_init` the deferred flash, then PM SUSPEND, on which the driver sends Deep Power-Down
(0xB9) and applies the sleep pinctrl. The architect chose deep power-down over a bare CS# pull-up. The sleep pinctrl
state had no CS# pull-up on the Wio L1 (our overlay deleted upstream's), SenseCAP Solar, Wio L1 Pro 1W and XIAO
nRF52840; added. `ext_flash_init()` resumes a suspended part, so a factory `erase` still reaches it. Verified on the
Wio with a bit-banged RDID: ff ff ff in DPD, 85 60 15 after Release, on a normal boot, a first-boot format and a
runtime `erase`. The other three boards are compile-checked. Companions leave the flash in standby while mounted.

## 20. Design notes (moved out of code comments, 2026-10-06)

**Why `/ext` comes up on first use (`ext_flash_init()`).** The flash sits behind a GPIO-switched rail on several
boards, and a boot-time JEDEC read went out before a cold rail had come up: the driver failed, `/ext` stayed unmounted
and contacts silently fell back to internal flash. A warm reboot keeps the rail charged; the first boot after a UF2
update (seconds in the bootloader, rail off) did not. Each role reaches the init on its own path, so it is
idempotent: `-EALREADY` means an earlier call already ran it, whatever its result.

**A format unmounts through the VFS first.** Clearing a local "mounted" flag is not enough: Zephyr would still hold
`/lfs` mounted, `flash_area_flatten` would destroy the superblock under an active LittleFS, and every later file
operation would hit erased blocks ("Corrupted dir pair at {0x0, 0x1}"). `FS_FSTAB_DECLARE_ENTRY` exposes the mount
struct generated from the DTS fstab; `fs_mount()` on a blank partition formats it (`littlefs_fs.c`: mount fails,
format, mount).

**A format remounts `/ext` too.** It was unmounted and flattened above; left unmounted, a runtime format (factory
reset, or the first-boot "no prefs" format) would leave `/ext` down for the session, the store would fall back to
`/lfs`, and contacts and channels would be migrated back to `/ext` on the next boot ("Migrating contacts to external
storage").

**`zephcore_fs_format_all()` is the only path that erases the LittleFS volume.** Deleting files cannot recover a
volume another firmware has written into: on nRF52840 the Adafruit core's InternalFileSystem lives at 0xED000, inside
our `lfs_partition` at 0xD4000, and its `format()` overwrites our top 7 blocks.
It unmounts `/lfs` (and `/ext`), flattens `lfs_partition`, `storage_partition` (the BLE bonds' NVS) and
`qspi_storage_partition` where each exists, and remounts.

## 21. Design notes (moved out of code comments, whole tree, 2026-10-06)

### `adapters/datastore/ZephyrDataStore.cpp`, `app/RepeaterDataStore.cpp`

**First boot of a volume (`adoptVolume()`).** `/lfs/_zc_init` is written after the first clean boot of ZephCore, so
the decision runs once per volume (also in `docs/ARCHITECTURE.md` 7.2):
- no prefs, or prefs whose radio preset is implausible (a file in some other layout): format everything, bonds
  included;
- our prefs plus `/lfs/settings`: an upgrade from ZephCore <= 1.16.1 on nRF52, whose file-based bond store left old
  application code where the NVS bond partition now is. Bytes there can pass NVS sector validation and hang
  `settings_load()`, so BLE never advertises. Only the NVS is erased; identity, prefs and contacts stay and the phone
  pairs again. (On nRF54L and MG24 `/lfs/settings` is the live bond store, but a volume that has booted this firmware
  once has the marker.)
- our prefs and no `/lfs/settings`: the bonds already live in NVS, everything is kept.

**Contacts: superseded 2026-12-14 by §29.** Until then the contacts file was replaced atomically only on `/ext`
and rewritten in place, then truncated, on `/lfs`, on the reasoning that two copies do not fit 128 KB. The in-place
rewrite needs that second copy too: LittleFS keeps the old blocks until the sync (§29).

**A server role counts only its own files as "this role's data" (`hasRoleData()`).** The roles are deliberately not
interchangeable: a companion's contacts and blob cache would eat into the same 128 KB the repeater needs, so a
repeater that boots onto a companion volume formats it. The reverse already happens, because
`ZephyrDataStore::hasPrefs()` tests `/lfs/new_prefs`, which a repeater volume never has. Repeater, room server and
observer do share the store and base path and use the same prefs layout, so switching among them keeps the node's
identity, which is what an operator wants. The check is self-limiting: `loadPrefs()` persists defaults on the first
boot and `main_*.cpp` saves a generated identity on the same boot, so one of the files exists afterwards.

### `helpers/NodePrefs.h`, `helpers/boot_prefs.h`

**One definition of the accepted radio ranges (`ZC_RADIO_*`).** It is used by everything that accepts or validates a
radio preset: the USB CLI, the companion protocol, the observer CLI and the load-time checks in both datastores. The
ranges used to be copied into six places and drifted. When 2.4 GHz support landed the setters were widened and the
loaders were not: a node accepted `set freq 2450`, saved it, and silently reverted to factory defaults on the next
boot because the load-time guard still capped at 960 MHz. A setter must never accept what the loader throws away.
FREQ spans both LR2021 RF paths, sub-GHz (150-960 MHz) and the high band (1.9-2.5 GHz); a board whose radio cannot
reach the high band is limited by its driver. `BW_MAX` is the one per-build value: only the LR2021 implements the
wide 203/406/812/1000 kHz set, and every other driver maps an unknown bandwidth to 125 kHz instead of refusing it.

**`CAD_OFFSET_MIN/MAX`.** The range of the adaptive-CAD operating offset, in levels from the family base. It is wide
on purpose: a dense hilltop can need a much higher detPeak than a quiet valley node. The per-family absolute clamp in
the driver (SX126x 15-40, LR11xx/LR20xx 48-90) is a firmware guardrail, not a chip limit (cadDetPeak is a full
`uint8_t`); it keeps the staircase out of "CAD never fires" and "CAD always busy". The offset range must match
`CAD_LEVEL_MIN/MAX` in `adapters/radio/radio_common.h`, because both index the per-level statistics array.

**`leds_disabled` is magic-encoded in the legacy server layout (`LEDS_PREF_ON/OFF`).** It occupies the byte that held
`agc_reset_interval` (offset 120), retired with periodic AGC recalibration. The byte cannot be read as a plain 0/1:
the old command stored seconds/4, so an upgraded node has an arbitrary small integer there and a non-zero test would
silently switch its LEDs off. Anything that is not one of the two magic values is a legacy AGC interval and decodes
to the default, LEDs on; the first `savePrefs()` claims the byte. The companion layout always stored a plain 0/1 at
its own offset 93.

**`_reserved_apc_enabled` / `_reserved_apc_margin`** were Adaptive Power Control, removed in 1.16.6. The two bytes are
still read and written at their offsets in both legacy layouts (companion `new_prefs` 94/95, server `prefs` 292/293;
`helpers/PrefsCodec.cpp`), because every field after them is positional. They must not be reused: an upgraded node
still carries its old APC values there.

**`display_rotate` and `input_rotate` are separate, and common to both roles.** A repeater board with an OLED can be
mounted upside down as well as a companion, and the joystick boards ship a repeater image too. `display_rotate` turns
the panel 180 degrees in hardware and is honoured only where `MC_DISPLAY_ROTATE_SUPPORTED`; other panels report it
unsupported. `input_rotate` swaps the joystick/D-pad axes to match; the two are not always wanted together, since a
screen can be remounted without moving the stick.

**`tz_offset` never reaches the clock.** An offset from UTC in hours, -12..+14 in quarter-hour steps, applied only
when a clock is formatted for the local display. A negative offset applied to the clock itself would read as a backward jump to every
timestamp consumer at once (advert timestamps, the repeater ACL's monotonic `sender_timestamp` gate,
`discovery_mod_timestamp`, MeshTimeSync), and a backward clock is a silent mesh-wide mute. The CLI's `clock` and `time` stay UTC for the same reason. On a headless repeater
the field is inert.

*2026-10-22, upstream `7a0fde29` (#3610):* the field is a `float` of hours, as upstream's `NodePrefs::tz_offset`
now is, so the companion prefs.json carries the same value under the same `comp.tz_offset` key (servers:
`zc.tz_offset`, ZephCore-only). Upstream accepts any float in range; ZephCore accepts quarter hours only (every zone in use is
one: +5:45 Nepal, +8:45, +12:45/+13:45 Chatham) and `sanitizeNodePrefs()` snaps a loaded value to the nearest
quarter hour (NaN or out of range -> 0, UTC). Consumers never use the float directly: `helpers/tz_offset.h` turns it
into whole minutes (`tz_offset_minutes()`) and formats it. Older ZephCore reading a newer prefs.json gets
`atoi("5.5000")` = 5, a whole-hour offset and no failure. The two legacy binary layouts still hold one signed
whole-hours byte (offsets 171 / 308): `PrefsCodec` reads it into the float once, at migration. The codec tests check that byte by value, outside the
byte tables, since its struct width no longer matches the file's. (The test-only encoders went on 2026-11-12, §25.)

**`cad_base` records the base the offset was learned against** (0 = never stored, a node upgrading from a build
without the field). `cad_offset` is a signed offset from a per-SF, per-bandwidth base table in the driver, so
changing that table silently points a stored offset at a different absolute detPeak. The probe statistics behind the
offset are RAM-only and die at the reboot an upgrade involves, but the offset is persisted, so after a table change a
converged node would operate somewhere it never measured. With the base recorded the firmware corrects it at boot
(`LoRaRadio::setCadParams`) and no "run `set cad.reset` after upgrading" release note is needed.

**`sanitizeNodePrefs()` guards values that came off flash.** The atomic replace in every `savePrefs()` and LittleFS's
own CRCs rule out a torn write, so this is about a blob that is intact and semantically wrong. Several fields make a
node look bricked when they are: `auto_shutdown_mv` powers it off seconds after boot, `ble_pin` locks pairing out, and
the char fields are stored as fixed-size blocks with no terminator, so an unterminated one runs every later `%s` off
the end of the struct. Both prefs decoders call it (`PrefsCodec.cpp`). Fields whose whole range is legal
(`autoadd_config`, `discovery_mod_timestamp`, the `v_contact_*` sentinels) are left alone.

**`path_hash_mode` defaults to 1 (2-byte path hashes) for every role.** A ZephCore default; Arduino MeshCore ships 0
(1-byte) everywhere, which collides far more often on a dense mesh. The default used to live only in the
`RepeaterMesh` and `RoomServerMesh` constructors, so a fresh companion originated 1-byte floods and reported mode 0 to
the app, and `set path.hash.mode default` wrote 0 even on a repeater that had booted at 1. Deployed nodes keep what
they stored; only a factory-fresh node changes.

**The auto-shutdown default is set in `initNodePrefs()`.** It is a companion-only feature and `main_companion.cpp`
used to assign it by hand right after the call. A default listed at one call site is invisible to every other caller,
the same drift that once zeroed `probe_interval` and `cad_auto`. It matches what `sanitizeNodePrefs()` uses. 0 means
disabled and is a legal stored value.

**`apply_boot_prefs()` and its place in the boot order.** It pushes the prefs that drive hardware directly (LED gate,
GPS duty) into their managers. It must run after `loadPrefs()`: before it the struct holds the `initNodePrefs()`
defaults (LEDs on, `gps_interval` 300, the companion value), and on a repeater or room server `loadPrefs()` is also
where the 48 h GPS default is set and persisted; calling too early gives a correct CLI readback and disagreeing
hardware. It must run after `ui_init()`, so the heartbeat cycle exists to be stopped, and after the GPS fix and event
callbacks are registered, because `gps_enable()` starts acquisition at once. With `gps_time_sync` the GPS is put in
repeater (time-sync-only) mode and `prefs.gps_enabled` is applied, as upstream's `applyGpsPrefs()`; only roles that
own the GPS pass true.

## 22. Legacy codec frozen again after PR #79 (2026-10-09)

PR #79 (LED brightness) added `led_brightness` to both binary codecs and raised `COMPANION_PREFS_SIZE` /
`SERVER_PREFS_SIZE` to 273 / 312, with the pinned layout tests edited to match. Its first version put the byte at
companion offset 174, in front of the WiFi fields: a 272-byte legacy file then decoded with `led_brightness` taken
from `wifi_enabled`, the SSID short of its first character and the password empty. The review moved the byte to
the end, which was harmless but still wrong: no firmware ever wrote a binary file with that byte, because the
binary files are only read, once, to migrate (§14, §16). The setting is persisted by its `prefs.json` key alone
(`zc.leds_brightness`, `ZcCommonJson`).

Reverted: `PrefsCodec.{h,cpp}`, `tests/unit/prefs_codec_tests.cpp` and the two `tests/catalog.json` names are
back to the 272 / 311 layout. `led_brightness` is checked in the `prefs.json` round-trip tests instead
(UNIT-PJSON-001/002), explicitly, because those tests compare through the binary layout and so do not see a
`prefs.json`-only field. Other fields of that kind: `gps_enabled_set`, `powersaving_set`, `auto_shutdown_set`,
`gps_standby_max`.

Rule (now in `AGENTS.md`): settings persist in `prefs.json` only; `PrefsCodec`, its size constants and its
pinned tests do not change.

## 23. `zc.og_home` (2026-10-12, 1.18.0)

Companion `prefs.json` gains `zc.og_home` (`NodePrefs::offgrid_home_freq`, MHz, 0 = none): the frequency the device
off-grid toggle left, see `06-companion.md` §14. `prefs.json` only, checked explicitly in UNIT-PJSON-001 like the
other fields outside the binary layout. `sanitizeNodePrefs()` zeroes a value outside the radio frequency range.
`repeat.disable` is unchanged on disk; a flag stored on a non-off-grid frequency is dropped after load by
`offgridNormalize()` (main_companion), not by the decoder.

## 24. `gps.fence` and `gps.guard` (2026-11-12, GPS guard)

`NodePrefs.gps_fence` (int32, metres, -1 = `CONFIG_ZEPHCORE_GPS_GUARD_FENCE_M`, 0 = off) and `gps_guard` (1 = on), in
upstream's `gps{}` section under upstream's keys, written only by builds with `CONFIG_ZEPHCORE_GPS_GUARD`, as
upstream writes them only under `GPS_GUARD`. A build without the option drops both keys on its
next save, so a node moved back to a guard build comes up with the guard on and the Kconfig fence. Not in either
legacy binary layout. `sanitizeNodePrefs()`: `gps_guard` falls back to 1, a fence outside -1..20000000 to -1.
Behaviour: `10-peripherals-power.md` §24.

## 25. Legacy encoders removed (2026-11-12)

`companionPrefsEncode()` and `serverPrefsEncode()` had no production caller since `prefs.json`: the stores only
decode a legacy file once, at migration. Removed on the maintainer's request (test de-bloat, LLD 12 §19). The
decoders, size constants, offsets and file lengths are unchanged, so the §22 freeze holds for what ships.

The tests no longer go through an encoder. `tests/support/prefs_layout.h` holds the two offset tables (moved
verbatim out of `prefs_codec_tests.cpp`), one shared `sample()` for the codec and `prefs.json` tests, and
`companionFile()` / `serverFile()`, which build the file bytes from the tables. Comparisons are field by field over
the tables plus `tz_offset` and `leds_disabled` (`checkCompanion()` / `checkServer()`).

- UNIT-PREFS-001/006 now decode a table-built file with the pads filled with `0xEE` and compare every field;
  they absorb the round trips UNIT-PREFS-002/007, which are gone.
- UNIT-PREFS-003/008 (every historical length), 004, 005, 009 and the whole-hours tz byte in 011 are the same
  checks over table-built bytes.
- UNIT-PJSON-001/002/004 compare through the tables instead of through encoded bytes.
- Mutation check: shifting `screen_off_secs` to 147 in the table fails UNIT-PREFS-001 and -003.

## 26. `gps.ffix` and `comp.ble_name` (2026-11-15, upstream #3823 #3754)

Two upstream keys, under upstream's names: `gps.ffix` (`NodePrefs::gps_first_fix`, int32, seconds; -1 = Kconfig
default, 0 = no limit; the range guard resets anything outside -1..86400 to -1) in `GpsJson`, both roles; and
`comp.ble_name` (`NodePrefs::ble_name[32]`, "" = default) in `CompJson`. Absent from a file, both keep their
defaults (UNIT-PJSON-003). Neither is in the legacy binary layouts, which are decode-only. LLD 10 §29, LLD 06 §23.


## 27. `zc.cad_ceil` (2026-11-19, `cad.ceiling`)

`NodePrefs::cad_ceiling` (uint8, seconds, 5-59, default 15) in `ZcCommonJson` as `cad_ceil`, both roles. Absent from
a file it keeps the default (UNIT-PJSON-003); `sanitizeNodePrefs()` resets anything outside 5-59 to 15, the default
rather than a boundary, since there is no "off". Not in the legacy binary layouts. LLD 02 §27.

## 28. `ro_pass` (2026-12-07, upstream `50b7dd73`)

`NodePrefs::ro_password[16]` after `guest_password`, in `ServerJson` as `ro_pass` (upstream's key and place),
terminated by `sanitizeNodePrefs()`, "" by default (off). Not in the legacy binary layouts (their tables use
`offsetof`, so the new member moves nothing in the files). UNIT-PJSON-002. LLD 07 §33.

## 29. Contacts in chunk files (2026-12-14, GH #131)

**Cause.** `saveContacts()` rewrote `/lfs/contacts3` in place and truncated it. LittleFS is copy-on-write: the blocks
of the committed file stay allocated until `fs_sync()` commits the new version, so the rewrite needs as many free
blocks as the file holds, the same as the atomic replace it was meant to avoid. At 350 contacts the file is 53,200 B,
14 of the 32 blocks; with identity, prefs, `channels2` and `adv_blobs` there are not enough free blocks, the write
fails with ENOSPC, the sync keeps the old version, and the change is lost at the next reboot while the app saw OK.
Reported on a T1000-E (no QSPI), boundary about 322 contacts. UNIT-CHUNK-001 reproduces it on the host.

**Upstream** (`examples/companion_radio/DataStore.cpp`, `0ec90837`): `openWrite()` on nRF52 unlinks the file and
writes a new one, which frees the blocks first but loses every contact on a power cut during the save.

**Design** (`adapters/datastore/ZephyrFsChunks.{h,c}`, the same on `/lfs` and `/ext`):
- The list lives in `<base>.000`, `<base>.001`, ... (`base` = `/lfs/contacts3` or `/ext/contacts3`). A chunk holds
  `f_frsize / 152` whole records, one block (26 on 4 KB blocks, 3,952 B); the last may be shorter. The record count
  per chunk comes from `fs_statvfs()`, so other erase sizes need no settings. Flat files in the volume root: a
  subdirectory would cost a metadata pair, two of the 32 `/lfs` blocks.
- **Save:** each chunk is compared with the records it should hold, streamed one record at a time (two 152 B buffers,
  no heap); only a chunk that differs is written, through `zephcore_fs_atomic_write()`. Chunks past the new end (and a
  leftover `.tmp`) are removed. A save needs one free block. A save with nothing changed writes nothing
  (UNIT-CHUNK-003); one changed contact rewrites one block instead of 14.
- **Write cost:** the common changes (a rename, an advert updating a contact) cost one block instead of the whole
  file. A delete near the front shifts every later record (`BaseChatMesh::removeContact()`), so every later chunk is
  rewritten: about the old cost plus one metadata commit per chunk.
- **In steps since 2026-12-24:** the companion writes one chunk per loop pass (§32).
- **Power loss:** each chunk is atomic, the list is not. Chunks are written front to back, so after a delete a record
  that moved into an earlier chunk can be present twice, never missing; `CompanionMesh::onContactLoaded()` drops a
  record whose key is already loaded. A cut before the stale last chunk is removed can bring back the contact just
  deleted. UNIT-CHUNK-005 cuts power at ~100 points of such a save.
- **Migration from a single `contacts3`** runs before the load (`loadContacts()`) and before every save. Writing all
  chunks while `contacts3` exists would need the second copy again, so it goes from the tail: copy the last chunk's
  worth of records into the chunk they belong to, then shrink `contacts3` by them (`lfs_file_truncate_` only moves the
  head back in the CTZ list, no copy) and sync. Each step takes one block and frees about one, so one free block is
  enough (UNIT-CHUNK-006). `<base>.mig` (empty, inline in the metadata) marks a migration in progress: without it,
  chunks next to a `contacts3` are older than it (written before a downgrade) and are removed first (UNIT-CHUNK-007).
  A step can be repeated after a power cut; while `contacts3` exists the loader reads it first and then the chunks
  after the one its tail would go to, so the order is kept and nothing repeats (UNIT-CHUNK-004, ~100 cut points). With
  no free block the migration stops, every contact still loads, and saves fail as they did before.
- **`/ext` migration** (`migrateToExternalFS()`): what `/lfs` holds is converted to chunks there, then copied to
  `/ext` highest index first, so `/ext` chunk 0 exists only once every chunk does; then the `/lfs` copy is removed.
- **Downgrade:** older firmware finds no `contacts3` and starts with no contacts.

**Host tests** (`zephcore_fs_unit`): the chunk store and `ZephyrFsUtil.c` against the pinned LittleFS
(`modules/fs/littlefs`, compiled into the test) on a 32 x 4 KB RAM device with the `/lfs` cache and program sizes,
behind a `fs.h` stand-in (`tests/support/lfs/`) that maps flags as Zephyr's backend does. CI fetches littlefs at the
revision in `zephyr/west.yml` (`.github/workflows/tests.yml`); a west update that moves it updates that line.

**Bench, 2026-12-14, T1000-E companion (no QSPI), bench channel, factory reset first:** on the old image (dev,
build of 2026-12-13) 350 contacts added over USB were all stored (80 of 128 KB used); renaming contact 100, waiting
40 s and rebooting brought the old name back (the bug). The new image (UF2 over it, data kept) migrated the 350
contacts with order and names identical, 80 KB used. Then, each followed by a reboot and a full contact dump: the
rename was kept; deleting contact 5 (every later chunk shifts) left 349 in order; a new contact was kept; removing
contact 200 and resetting with a 1200-baud touch 10 s later (no reboot-time flush) kept the removal. Removing every
contact removed the chunk files (24 KB used). Built for t1000_e, wio_tracker_l1, rak4631 and xiao_esp32s3.

**Bench, 2026-12-14, Wio Tracker L1 companion (`/ext` QSPI), the architect's live node:** 1.19.0 (build of
2026-12-11) with a full table, 350 contacts in `/ext/contacts3`, 88 of 2048 KB used. The new image (UF2, data kept)
migrated them on `/ext`: keys, names and order identical; the only raw differences were advert timestamps that
arrived meanwhile. One contact renamed (its own record with a changed name), 40 s, reboot: kept; its original
record written back, reboot: original name, only `lastmod` changed. Not run: the `/lfs` to `/ext` chunk copy in
`migrateToExternalFS()`, which needs a node whose contacts sit on `/lfs` while `/ext` is empty.

**Left out:** a failed save is still only logged; `flushDirtyContacts()` clears the dirty flag either way and the app
is not told.

## 30. `zc.lowbatt`, `lb_eco`, `lb_sleep`, `lb_resume`, `eco` (2026-12-22)

Server `prefs.json` only. The three limits are checked together (2100-4200 mV, sleep < eco < resume); a file that fails
gets all three defaults. Absent keys leave the mode off. Entering and leaving hibernate writes the `/lfs/shutdn` marker once each.

## 31. ACL and region map: atomic replace (2026-12-24, audit 05 item 3.1)

When the ACL is written, and the flush before a reboot: LLD 07b §12.

`ClientACL::save()` and `RegionMap::save()` are upstream text over the `FILESYSTEM` shim, whose `open(path, "w")` removed
the file first. A power cut, a reset or a full volume before `close()` left no `/acl` or `/regions2`: every saved client or
region gone. The fix is in the shim, so the shared files are untouched: `"w"` opens `<path>.tmp`, and `File::close()` syncs
and renames it over the file, unless a write came up short, in which case the old file stays. `zephcore_fs_atomic_write()`
was split into `zephcore_fs_atomic_begin()` / `_commit()` for it, so there is still one implementation. `close()` is void
as in Arduino: a failed sync or rename is only logged. A failed write still makes `RegionMap::save()` return false.

**Room for the second copy.** A save now needs the file's size free: at most 4,352 B (32 clients) and 5,258 B (32 regions).
On 4 KB blocks and 128 KB or more that is nothing. On the LoRa-E5 (16 blocks of 2 KB) it was simulated with 400 rounds of
ACL, region and prefs saves: no failure with both tables full, or with a further file (`filter`) and `prefs.json` up to
2 KB. With both tables over 4 KB (31+ clients and 25+ regions), a `filter` file and a `prefs.json` over 2 KB, one block is
missing and the ACL and region saves keep failing, the old files staying in place. Accepted: it needs a hop filter and
nearly full tables on that one board, and the alternative is to delete first again.

**Tests** (`zephcore_fs_unit`, on LittleFS): UNIT-FS-001 replace, UNIT-FS-002 power cut after every program/erase of a save,
UNIT-FS-003 a file that does not fit. 002 and 003 fail on the old shim. Not on hardware.

## 32. Contacts saved one chunk per loop pass (2026-12-24, audit 05 finding 8.2)

A delete near the front rewrites nearly every chunk (§29). In one go that held the main thread for 6.4-7.6 s on the Wio (QSPI) and
3.5-5.4 s on the T1000-E. The radio keeps receiving, but its ring holds 7 packets, and ACKs wait.

- `zephcore_chunks_save()` takes a `struct zephcore_chunks_step`: it compares one full chunk, writes it if it differs, notes the next
  chunk, its first record and the records per chunk, and returns. The last chunk and the removal of stale ones are one step. NULL is the whole list, for the flush
  before a reboot or power-off.
- `CompanionMesh::loop()` does one step while `contactsSaveDue()`; the main loop then posts `TX_DRAIN` to itself. The next pass takes
  received packets, app frames and due sends first. `notifyTxQueued()` is not used: it would replace a pending send wake-up.
- **A change during the save.** `markContactsDirty()` zeroes the step, so the save compares from the first chunk again: a delete
  moves records from later chunks into ones already written, and going on would leave them in no file. Every change of the list
  goes through it. A substantive change also restarts the 5 s delay, with the save half done; that state is as safe as a power cut.
- **Rejected:** starting at chunk 0 on every step, without state. Rereading the earlier chunks made the steps on QSPI grow from 0.7 to over 1 s.
  Checking for a migration and `fs_statvfs()` on every step also cost much: steps of 0.7-0.9 s and a last one of 2 s.

- Going on to the first chunk that differs, in one step, is out too: for a new contact that read 13 chunks first, 1.2-1.3 s on QSPI. One chunk
  per step gives several pauses of 0.35-0.84 s (2026-12-25).

**Tests:** UNIT-CHUNK-009 (one chunk per call, deletes, a change and an addition in between, power cuts inside every step),
UNIT-COMP-SAVE-001 and -002 (one file per pass, restart after a change, the flush finishes).

**Bench**, one contact deleted near the start, 43 messages at 0.4 s intervals during the save (no ACKs, so no collisions):

| | before | after |
|---|---|---|
| Wio Tracker L1, 342 contacts: longest pause | 6.4-7.6 s | 0.56 s |
| T1000-E, 343 contacts: longest pause | 4.0-5.4 s | 0.44 s |
| T1000-E: messages arrived | 36 and 40 of 43 | 43 of 43 |
| T1000-E: slowest of 12 ACKs (messages every 1.5 s) | 3.4 s | 0.5 s |

The Wio got 43 of 43 after; before, a phone was taking its messages, so there is no figure. The save as a whole takes about as long as before
(5-6 s). On the T1000-E a reboot and a reset through the 1200-baud touch about 1.8 s into the save lost no contact and kept the order.
