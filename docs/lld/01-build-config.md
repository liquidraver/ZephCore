<!-- Published copy of the maintainer's working notes for this area; local bench details removed. -->
# LLD 01 — Build & Configuration System

> Slice 1 of the restructure program. Status: **Pass A + Pass B complete (2026-09-23)**, verified, uncommitted.
> Class (HLD §9): **Platform** — no Arduino counterpart (Arduino uses PlatformIO `platformio.ini` envs), so
> restructuring here has no upstream porting cost.

## 1. Purpose and scope

Turns a board string plus optional user confs into a firmware image. Owns:

| Artifact | Lines | Role |
|---|---|---|
| `zephcore/CMakeLists.txt` | 977 | platform detection, conf/overlay chain, auto-includes, source selection, post-build |
| `zephcore/cmake/zephyr_patches.cmake` | ~250 | apply `patches/zephyr/*.patch` + `patches/modules/*/*.patch` into the west tree (idempotent, stamped) |
| `zephcore/zephyr/module.yml`, `zephcore/drivers/{CMakeLists.txt,Kconfig}` | ~35 | ZephCore as a Zephyr module: own drivers, bindings, headers (§26, ADR 0030) |
| `zephcore/sysbuild/CMakeLists.txt` + `sysbuild.conf` + `mcuboot.conf` | ~90 | MCUboot image: patches and partition sharing (flash size comes from the DTS, §21) |
| `zephcore/Kconfig`, `Kconfig.psram` | 1208 | ZephCore options (catalogue §7) |
| `zephcore/prj.conf`, `boards/common/*.conf|*.overlay|*.dtsi` | 33 files | shared config layers and feature overlays |
| `zephcore/boards/<platform>/<board>/` | 43 boards | per-board conf, overlay, partitions, optional DTS/Kconfig (31 custom, 12 in-tree) |
| `build.sh` (workspace root) | 394 | release matrix: builds and names every published artifact |
| `west.yml` | 13 | Zephyr pin |

**Not in scope:** the content of patches (radio slices 3–5), driver code, `gen_provider_catalog.py` internals
(touched only where it holds a board list), CI workflow files (gitignored).

## 2. Arduino mapping

None. Arduino MeshCore selects hardware through PlatformIO environments (`variants/<board>/platformio.ini`).
The **board set** should track upstream variants, but the mechanism is ours.

## 3. Interfaces

**Inputs (user-facing):**
- `west build -b <board>[/<qualifiers>] zephcore [--sysbuild|--no-sysbuild] -- -DEXTRA_CONF_FILE="<confs>" [-DCONFIG_X=…]`
- Role and feature confs in `boards/common/`: `repeater`, `room_server`, `observer`, `repeater_uplink`, `debug`,
  `debug_esp32`, `hangdebug`, `gps_debug`, `healthcheck`, `packet_logging`, `lbt_logging`, `wifi_ota`, `serial_companion`,
  `pm_esp32`, `esp32s3_usb`, plus board-local variants (`heltec_t114/no_display.conf`, `*/bringup.conf`) and
  `boards/linux_native/<preset>.conf`.
- `prj.conf` is production (`CONFIG_LOG=n`), so a conf that wants logs must say `CONFIG_LOG=y` itself (`debug`,
  `gps_debug`, `healthcheck`; the last lacked it until 2026-09-27 and logged nothing). `packet_logging` keeps
  `CONFIG_LOG=n` on purpose: its lines are `printk` and the console must carry nothing else (DESIGN R6.5).

**Outputs:** `zephyr.uf2/.hex/.zip` (nRF52), `.hex` (nRF54L, MG24, STM32WL), `zephyr.bin` or MCUboot
`zephyr.signed.bin` + merged image (ESP32), native executable (Linux); `FIRMWARE_VERSION`, `FIRMWARE_BUILD_DATE`,
`FIRMWARE_BUILD_EPOCH` and role macros (`ZEPHCORE_COMPANION|REPEATER|ROOM_SERVER|OBSERVER`) injected into C.

**Side effect:** patches and new files are written **into the shared west tree** (`zephyr/`, and `modules/` for any `patches/modules/<module>/`; none since
2026-12-14, when the loramac-node module patch went with the TTGO LoRa32's move to LoRa Basics Modem, LLD 05 §23).

## 4. Execution model (configure-time pipeline)

```mermaid
flowchart TB
    B[apply patches<br/>also run from sysbuild before MCUboot] --> A
    A["user input: EXTRA_CONF_FILE / overlays kept apart from derived lists<br/>(+ sysbuild cache recovery)"] --> C
    C["cmake/zephcore_board.cmake (shared with sysbuild)<br/>board dir (exactly one) → platform; manifest capabilities"] --> R
    R["build class: role + debug from user conf NAMES or -DCONFIG_ZEPHCORE_ROLE_*"] --> E
    E["conf chain: zephcore_common → platform_common → esp32c3s3_common → generated version conf → board.conf"] --> F
    F["ESP32 auto-includes by build class<br/>80 MHz overlay · coretemp overlay (not classic) · pm_esp32 (manifest light_sleep) · wifi_ota · esp32s3_usb · debug_esp32"] --> G
    G[user extras last + auto-pair .conf→.overlay] --> H
    H[partitions.overlay last; lists written to cache once] --> I
    I[find_package Zephyr → Kconfig + DT resolved] --> V
    V[assert Kconfig role == build class] --> J
    J["source selection by CONFIG_*: core, radio adapter, role block, transport, UI, OTA"] --> K
    K[post-build: DFU zip if adafruit-nrfutil on PATH]
```

(Diagram shows the post-slice-1 pipeline. Before: platform from a 28-name regex, 7 separate board-dir globs,
role by substring match, version kept by hand in two places.)

Precedence rule (both Kconfig and devicetree): **later wins**; order is common → platform → S3/C3 → board →
auto-includes → user extras → `partitions.overlay`.

## 5. State machines

None at runtime. The patch applier is a small state machine per target tree:
`stamp missing | stamp stale | stamp matches but paths clean (reverted tree)` → reset affected files → apply → write stamp.

## 6. Data owned

- Stamp files `<tree>/.zephcore_<label>.stamp` (hash of target HEAD + patch contents, then the patched files, §25).
- CMake cache variables `EXTRA_CONF_FILE`, `EXTRA_DTC_OVERLAY_FILE` (written with `CACHE … FORCE`).

## 7. Configuration (Kconfig)

`Kconfig` + `Kconfig.psram`: **84 symbols** — 41 int, 36 bool, 5 string, 1 hex, plus the role choice
(`ZEPHCORE_ROLE_COMPANION|REPEATER|ROOM_SERVER|OBSERVER`, set by the role confs). 81 carry a prompt. Board Kconfig
files (`Kconfig.<board>`, 31 custom boards) `select` hardware-capability symbols such as `ZEPHCORE_UI_JOYSTICK`
/ `ZEPHCORE_UI_KEYBOARD`. Six symbols have role-dependent defaults (companion USB, timesync table size, joystick UI
design; GPS nav mode for repeater/room server).

- **46 of 84 symbols are never set by any `.conf`**; of the 42 numeric symbols, **33 are never set** — tuning
  constants exposed as Kconfig. That is acceptable (overridable with `-DCONFIG_…` for experiments), but each owning
  slice should state per symbol whether it is a real knob or a constant, and list it in its LLD config table.
  Not a slice-1 action.
- `ZEPHCORE_UI_CONFIRM_WINDOW_MS` (default 500) is set to 3000 in 15 board confs. Not a common value to hoist: per its
  help text, 3000 is for single-button boards whose ENTER is a `zephyr,input-longpress` event. It is a *hardware*
  property → candidate S1-15.
- Log levels use Zephyr's `Kconfig.template.log_config`; the 40 `*_LOG_LEVEL_*` lines in confs are valid even though
  grep does not find their definitions.
- No dead symbols (Phase 0's two "dead" UI symbols are selected from board Kconfig files).
- **2026-10-09:** `ZEPHCORE_LED_PWM` is a hidden symbol derived from devicetree
  (`def_bool $(dt_alias_enabled,heartbeat-pwm-led) || $(dt_alias_enabled,lora-tx-pwm-led)`, `select PWM`), the same
  pattern as `ZEPHCORE_UI_BUZZER`. It replaced the hand-set `CONFIG_PWM=y` in two `board.conf` files and the T096
  defconfig. It lives in the app's Kconfig, so MCUboot images never see it (LLD 10, "PWM LED and brightness").

## 8. Dependencies

- In: nothing in firmware depends on this slice at runtime; every slice depends on it at build time.
- Out: Zephyr build system, sysbuild, west, `git` (patch applier), `python -m esptool` / `adafruit-nrfutil`
  (release packaging), Zephyr SDK / cross toolchains (Linux).

## 9. Invariants

1. **Locally built firmware == released firmware** for the same board + role (stated in CMakeLists for the S3 USB
   auto-include). Release-only differences are limited to *layout* (MCUboot) and packaging.
2. Devicetree and Kconfig use the **same** precedence order (fixed 2026-08-28 after two field bugs).
3. App and MCUboot see the **same** `partitions.overlay` (else WiFi OTA silently reverts).
4. Patches are applied before **any** devicetree pass, including MCUboot's.
5. One owner per upstream file in `patches/zephyr`.
6. ESP32 repeater builds need `--sysbuild` (wifi_ota auto-included), the classic ESP32 included since 2026-12-29 (LLD 08 §36).
7. Light sleep only on boards whose DIO1 is RTC-wake-capable **and** validated — declared as
   `capabilities: light_sleep: true` in the board's `zephcore.yml`.
9. User extras win: user confs and user overlays come after everything derived; only `partitions.overlay`
   comes later still, so the app can never disagree with MCUboot about the flash map.
8. Build dirs must be short paths on Windows (MAX_PATH inside mbedTLS object dirs).

## 10. Known debt

- **Board identity is spread over four hand-maintained lists:** CMake platform regex (22 nRF + 6 ESP32 names),
  `build.sh` arrays (per platform), `gen_provider_catalog.py`, and `docs/supported_boards.md` / example README table.
  Adding a board means editing all of them; CLAUDE.md and the example README even cite stale line numbers
  (`~line 270`, `~line 517`; the real blocks are at 109 and 328).
- **Board-directory lookup is re-implemented 7 times** (board.conf, board.overlay, partitions.overlay,
  battery_curve.c, sd_quiesce.c in the app; board.conf and partitions.overlay again in sysbuild), each a
  `GLOB_RECURSE` + "take the first match" with a fallback path that only the `example_board` template satisfies.
- **Role and build class are guessed by substring** on `EXTRA_CONF_FILE` (`MATCHES "repeater"`, `"debug"`,
  `"observer"`) before Kconfig exists, while Kconfig holds the real role choice. Two sources of truth; any conf whose
  path contains `debug` (e.g. `gps_debug.conf`, `hangdebug.conf`) silently counts as a debug build and on ESP32 drops
  the USB companion transport and appends `debug_esp32.conf`. Current outcomes happen to be acceptable, but the intent
  is implicit.
- **Hardware capabilities are expressed as CMake board-name policy:** the light-sleep allowlist (a DIO1-wiring fact)
  and USB-OTG detection (regex over `board.overlay` text for `esp32s3_usb_otg.dtsi`). Violates HLD R4.1 in spirit —
  the board should declare the capability, the build should apply policy.
- **Cache hygiene:** `EXTRA_CONF_FILE` / `EXTRA_DTC_OVERLAY_FILE` are appended to their own cached values with
  `FORCE`, mixed with `PARENT_SCOPE` normal variables in `zephcore_auto_pair_overlay`. On a non-`--pristine`
  reconfigure the auto chain is likely prepended again (duplicates). Masked by the "always `--pristine`" rule.
  *Suspected, to verify.*
- **Server-role source blocks duplicated:** repeater and room-server lists (CLI, ACL, regions, transport keys,
  datastore, headless UI stubs, USB CDC) are near-identical. Headless-stub inclusion appears 3 times.
- **Adapters include driver-private headers** from inside the Zephyr tree (`zephyr/drivers/lora/native/sx126x`,
  `…/lr11xx`, `…/lr20xx`) — the extension API has no public include path. → slice 3.
- **Dead / stale:** `patches/modules/hal-espressif` block (directory no longer exists); WiFi-OTA comment block sits
  above the unrelated CPU-clock section; "legacy `<board>_<variant>.conf`" comment with no implementation;
  `sysbuild.conf` says "ESP32 repeater builds only" but release companions use sysbuild too; post-build ESP32 flash
  instructions print `write_flash 0x0` which is wrong for classic ESP32 (0x1000); `ZEPHYR_DIR` recomputed 3 times.
- **`build.sh`:** five near-identical per-platform loops; the 35-line DTS flash-size Python snippet is pasted twice;
  `wio_tracker_l1` release companions get `DOOM=y` via a command-line flag only (breaks invariant 1).
- **Version string in two places** (`CMakeLists.txt` and `CONFIG_BT_DIS_FW_REV_STR` in `zephcore_common.conf`).
- **`patches/zephyr-new` copies are never removed** from the Zephyr tree when a file is deleted from our repo.
- Patch applier's stale-reset path runs `git checkout -- <paths>` in the Zephyr tree, silently discarding
  in-progress driver edits when the patch set changed underneath them (status message only).

## 11. Simplification candidates

Arduino impact is **none** for every item (platform class). Effort S < 1 h, M < 1 day, L > 1 day.
"Inert" = same resolved conf/overlay lists and binary for every board (verified mechanically).

| ID | Candidate | Evidence | Effort | Risk | Behaviour | Decision |
|---|---|---|---|---|---|---|
| S1-01 | **Platform from board directory.** `boards/<platform>/<board>/` already encodes the platform; map dir → platform conf and drop the 28-name regex lists. Keep the qualifier regex only as fallback for boards with no dir, and `native_sim` rule. Simulation: identical result for all 43 boards. Removes the "add board name to CMakeLists" step from every board port. | CMakeLists.txt:109-131 | S | L | inert | |
| S1-02 | **One board-dir resolver** in a shared `cmake/zephcore_board.cmake` (used by app *and* sysbuild, like the patch modules): find the board dir once, **fail loudly on 0 or >1 matches**, expose `ZEPHCORE_BOARD_DIR` and the optional files. Replaces 7 glob blocks. | CMakeLists.txt:146-185, 421-435, 554-581; sysbuild/CMakeLists.txt:33-86 | S | L | inert | |
| S1-03 | **Idempotent list assembly:** preserve the user's original `EXTRA_CONF_FILE`/`EXTRA_DTC_OVERLAY_FILE` once, build the full lists in local variables with one `zephcore_add_overlay()` helper, write the cache once. Removes 5 copies of the if/else append boilerplate and the suspected non-pristine duplication. | CMakeLists.txt:187-194, 246-257, 386-413, 429-435 | S | L | inert (verify non-pristine reconfigure) | |
| S1-04 | **Explicit build classification:** one block computes `ZEPHCORE_BUILD_ROLE` and `ZEPHCORE_BUILD_DEBUG` from conf *basenames* (exact list, documented), all auto-include rules use those; after `find_package`, assert the guessed role equals `CONFIG_ZEPHCORE_ROLE_*` (fatal on mismatch). Decide whether `gps_debug`/`hangdebug` count as debug class (today: yes, by accident). | CMakeLists.txt:245, 318, 328, 367, 398 | S | L | inert if current classification kept | |
| S1-05 | **Board-declared capabilities instead of name policy:** light-sleep eligibility and USB-OTG become declarations in the board dir (see S1-08 for where); CMake keeps only the policy ("repeater ∧ light-sleep-ok → pm_esp32"). | CMakeLists.txt:318-326, 366-381 | M | M | inert | |
| S1-06 | **Consolidate server-role source blocks** (repeater + room server share one list; headless stubs selected once by "no UI design"). | CMakeLists.txt:675-754 | S | L | inert | |
| S1-07 | **Dead/stale cleanup:** drop hal-espressif block, misplaced/legacy comments, wrong ESP32 flash messages (or fix 0x1000), duplicate `ZEPHYR_DIR`, stale `sysbuild.conf` wording; fix CLAUDE.md / example README line references. | see §10 | S | L | inert | |
| S1-08 | **Board manifest (architectural).** One small machine-readable file per board dir declaring: display name, release roles/variants, artifact kind, capabilities (`light_sleep_ok`, `usb_otg`, …), catalog metadata. Consumed by `build.sh` (loop over boards instead of per-platform arrays), `gen_provider_catalog.py`, and the docs board table (generated). With S1-01 CMake no longer needs a board list at all. Format options: YAML (natural for Python/docs, CMake reads via a tiny Python helper — Zephyr already requires Python at configure) or a CMake-syntax file (native for CMake, awkward for bash/Python). | build.sh:8-80; gen_provider_catalog.py; docs/supported_boards.md | L | M | inert for firmware; release pipeline changes | |
| S1-09 | **`build.sh` de-duplication** (independent of S1-08): extract the flash-size snippet to `scripts/dts_flash_size.py`; one generic `build_role <board> <role> <artifacts>` function; add `--dry-run` that prints the command + artifact list so before/after can be diffed. | build.sh:239-390 | M | M | inert (diff dry-run output) | |
| S1-10 | **Release parity for `wio_tracker_l1` Doom:** move `ZEPHCORE_EASTER_EGG_DOOM=y` into that board's `board.conf`, or drop it from the release. | build.sh:88-92 | S | L | local builds change (gain Doom) | |
| S1-11 | **Single version source:** generate a one-line conf fragment (`CONFIG_BT_DIS_FW_REV_STR`) into the build dir from `ZEPHCORE_FIRMWARE_VERSION` and append it to the conf chain; delete the hand-kept copy. Check the release workflow still reads the CMake value. | CMakeLists.txt:465-476; zephcore_common.conf | S | L | inert | |
| S1-12 | **`rak4631` redundant lines** (`FLASH`, `USE_DT_CODE_PARTITION`, `BUILD_OUTPUT_UF2`). ESP32 16 MB flash (×6) / octal PSRAM (×5) stay per-board: they describe the module fitted, i.e. hardware. Do **not** hoist `ZEPHCORE_SD_FWID`. | Phase 0 boardconf | S | L | inert | |
| S1-15 | ~~Derive `UI_CONFIRM_WINDOW_MS` from devicetree~~ | Kconfig:1058 | — | — | — | **Rejected on evidence:** longpress presence does not predict 3000 (`thinknode_m1` is 3000 without longpress; ~12 longpress boards stay at 500). It is a per-board UX choice. |
| S1-16 | **Day-granular build epoch:** `FIRMWARE_BUILD_EPOCH` (and `_DATE`) are injected into every app TU; the epoch has 1-s resolution, so every configure changes every compile command and defeats ccache's direct mode. Truncate to 00:00 UTC — its only job is the mesh-time-sync "provably dead clock" floor, which stays valid (floor lower by < 24 h). Pinned `SOURCE_DATE_EPOCH` builds are unaffected. | CMakeLists.txt:459-463 | S | L | floor ≤ 24 h lower | approved as build-speed item (user request 2026-09-23) |
| S1-13 | **Stale `zephyr-new` files:** record the copied file list in a manifest next to the stamp; delete files that disappeared from our repo. | zephyr_new_files.cmake | S | L | inert | |
| S1-14 | **Louder stale-reset:** turn the silent `git checkout` of patched paths into a `WARNING` naming the files, so an in-progress driver edit is never lost unnoticed. | zephyr_patches.cmake stale branch | S | L | inert | |
| — | Driver extension headers need a public include path (`include/zephyr/drivers/lora/…` via zephyr-new). | CMakeLists.txt:636-671 | — | — | → slice 3 | |

**Verification harness (for all inert items):** a Haiku job configures every board × role (companion, repeater)
with `cmake` only (no compile) and dumps the final `EXTRA_CONF_FILE`, `EXTRA_DTC_OVERLAY_FILE` and resolved
`.config` + `zephyr.dts`; before/after must be byte-identical. Full builds of the Phase 0 baseline set
(a local tree) confirm binary identity with a pinned `SOURCE_DATE_EPOCH`.

## 11a. Decisions (architect, 2026-09-23)

- Inert batch approved: S1-01, 02, 03, 04, 06, 07, 11, 12, 13, 14 (S1-15 later rejected on evidence).
- S1-08 board manifest **approved, YAML** (`boards/<platform>/<board>/zephcore.yml`, Linux presets
  `boards/linux_native/<preset>.zephcore.yml`); it carries S1-05 (capabilities) and drives S1-09 (build.sh reads it).
  CMake reads only `capabilities.light_sleep`, by line match (no Python before `find_package`); `board_manifest.py
  check` enforces the canonical form.
- S1-10: Doom for `wio_tracker_l1` moves out of build.sh into the build config (local == release).
- S1-16 added on the user's build-speed request.
- Catalog questions settled by the Mesh America provider API spec (user-supplied, 2026-09-23): `maker` is the
  *hardware* manufacturer and tiles are grouped by it, so `seeed` is right for the LR2021 EVK (Seeed SKU
  100039980); folded devices attach by exact `name` and new ones group by maker, so the device-array order
  carries no meaning — the new sort is harmless (per-device role rows are unchanged). Follow-up: the spec's
  checkout validator could run in the catalog CI job.
- User-supplied `-DEXTRA_DTC_OVERLAY_FILE` overlays now **win** (architect, 2026-09-23): applied after every derived overlay, passed through verbatim, moved to the end if already listed. Only `partitions.overlay` comes later, because MCUboot must see the same flash map. Verified: a user overlay overriding `chosen zephyr,shell-uart` on rak4631 wins; configs without user overlays unchanged. (Previously they went first, i.e. lowest precedence.)

## 11b. Pass B log (2026-09-23)

Baseline: 97 configurations + 4 full builds (a local tree), images proven reproducible
(`repro` run: identical hashes, 100% ccache direct hits).

| Item | Change | Verification |
|---|---|---|
| S1-01/02/03/04/06/07/11/13/14/16 | `cmake/zephcore_board.cmake` (new, shared with sysbuild); conf chain rewritten with `zephcore_add_conf/overlay`; build class from conf names + post-Kconfig role assert; server-role sources merged (order kept); version generated into `<build>/zephcore_version.conf`; day-granular epoch; stale zephyr-new cleanup; loud stale-patch reset; dead hal-espressif block, ESP32 post-build messages removed `after1`: identical `.config`/DTS for all 97, but images changed and the Heltec V3 build failed — two board-file globs (`battery_curve.c`, `sd_quiesce.c`) still used the removed `BOARD_BASE`, so boards compiled another board's file. Fixed via `zephcore_board_file`. Harness now digests app sources in link order. `after2` vs `base_src`: identical `.config`, DTS and source lists for all 97; all 6 image hashes identical to baseline. Non-pristine reconfigure stable; a new `EXTRA_CONF_FILE` on reconfigure wins; role assert fires on a mis-named role conf and accepts `-DCONFIG_ZEPHCORE_ROLE_*`. |
| S1-12 | nothing to do: the three settings are only in common confs | grep |
| S1-15 | rejected on evidence | — |
| S1-08/05/09 | 46 manifests (43 boards + 3 Linux presets) generated from the old sources of truth; `scripts/board_manifest.py` (loader, `check`, `matrix`, `docs`); `build.sh` rewritten around the manifest matrix; `scripts/dts_flash_size.py`; `gen_provider_catalog.py` reads manifests (MAKER_BY_DEVICE, BOARDS, SOFTDEVICE tables deleted; SoftDevice derived from `CONFIG_ZEPHCORE_SD_FWID`, identical for all boards); board-specific catalog notes moved into manifests; `docs/supported_boards.md` lists generated | shim: all 88 release builds issue identical commands and artifact names (only diff: wio Doom flag, intended). Catalog: identical 41 devices / 121 options / makers / roles; tile ORDER differs (now platform → fold-before-new → name) |
| CI | `requirements.txt` gains PyYAML; catalog job now `pip install -r requirements.txt` (it installed nothing, and the generator now imports the manifest loader) | — |
| Found | `gen_provider_catalog.py` had no maker for "Semtech LR2021 LoRa Plus EVK" → `KeyError` whenever its firmware was among the assets. Manifest uses `seeed`. | — |
| S1-10 | Kconfig: `ZEPHCORE_EASTER_EGG_DOOM` default y if `BOARD_WIO_TRACKER_L1 && ZEPHCORE_ROLE_COMPANION` (a board.conf line would also have enabled it in the wio repeater, which has display + buttons); build.sh no longer passes it | plain wio companion `.config` == old release build; wio repeater unchanged |

## 12. Proposed order for Pass B

1. S1-07 (cleanup) and S1-12 (rak4631 lines) — trivial, warm-up.
2. Build the verification harness; capture the baseline.
3. S1-02 → S1-01 → S1-03 → S1-04 → S1-06 (CMake restructure, each verified inert against the baseline).
4. S1-11, S1-13, S1-14.
5. Architect decisions first: S1-05 + S1-08 (manifest format), S1-09, S1-10.

## 13. ESP32 SoC temperature overlay (2026-10-09, GH #107)

`boards/common/esp32_coretemp.overlay` (`&coretemp { status = "okay"; }`) is auto-included for every ESP32 build
except the classic ESP32, in every role. It sits beside the 80 MHz overlay in the ESP32 block of `CMakeLists.txt`
and uses the same board-string test as the WiFi OTA include (`NOT BOARD MATCHES "/esp32/"`).

Why an auto-included overlay and not a line per board: the sensor is a property of the SoC, not of a board, and
every Espressif SoC dtsi with the part declares the same disabled `coretemp` node. Why the CMake condition: a
devicetree overlay cannot test whether a label exists, and the classic ESP32 dtsi has no `coretemp` (a reference
is a dtc error); Zephyr's driver also excludes that SoC (`ESP32_TEMP depends on !SOC_SERIES_ESP32`). No Kconfig
line is needed: `CONFIG_SENSOR=y` is in `zephcore_common.conf` and `ESP32_TEMP` defaults on with the node.

Rejected: the reporter's patch, a copy of the node under the Nordic label `temp` in one board's `.dts`. It works,
but repeats SoC register data per board and leaves two nodes at one address. The consumer side is in LLD 10 §19.

## 14. Zephyr pin bumps (from 2026-10-15)

The procedure and the current pin live in the maintainer's west-update procedure, each bump's analysis in
`westchanges/<hash>_<date>.md`. This section records only what a bump changed in the build system and patch set.

**2026-10-15, `11808e9ea8a` -> `c136c73d7be` (`v4.5.0-rc2`, 385 commits).** `0001-lora-lr11xx-lr20xx-build`
rebased: upstream `bb0f4534b50` (fake LoRa driver) put `DT_HAS_ZEPHYR_FAKE_LORA_ENABLED` on the
`LORA_MODULE_BACKEND_NATIVE` `depends on` line that `0001` extends; ours (LR1110, LR2021) are appended after it.
No other patch, conf or source change. hal_silabs moved one commit (blobs unchanged). Harness `wu136` is the new
baseline. Two procedure lessons from this run:
- When a patch is rebased in a bump and the old pin has to be rebuilt as a baseline, the original patch must be
  in `patches/zephyr/` for that pass: the configure-time applier targets `../zephyr` only (not `ZEPHYR_BASE`),
  so a side worktree at the old pin cannot stand in for the workspace.
- `cfg_harness.py` does not clear its digest directory; files from an aborted run (for example
  `full_*_buildfail.txt`) survive into the next run with the same label and show up in `--diff`. Delete
  a local tree before re-running a label.

Found by this bump's sweep: `helpers/ui/ui_mesh_actions.h` named `struct k_event` without declaring it, and
`helpers/ui-button/ui_pages.c` includes it before any Zephyr header (since `448ff91`), the only compiler warning
in the smoke set (harmless: that file never calls `ui_mesh_actions_init()`). Fixed 2026-10-16 with a forward
declaration in the header.

**Kconfig warning cleanup (2026-10-16).** Five warnings that every sweep had to explain away came from conf lines
assigning symbols that do not exist on some builds. Fixed without changing any value:
- `USBD_LOG_LEVEL_WRN` (every production build, `LOG=n`), `NORDIC_QSPI_NOR_FLASH_LAYOUT_PAGE_SIZE=4096` (nRF52
  boards without QSPI) and `POWEROFF=y` (MG24, no `HAS_POWEROFF`) moved from `zephcore_common.conf` /
  `nrf52_common.conf` into `zephcore/Kconfig` as defaults ahead of `Kconfig.zephyr`, the pattern already used for
  `MAIN_STACK_SIZE` and `ESP_WIFI_HEAP`. **Such a redefinition must repeat the upstream `depends on`**: Kconfig
  ORs the dependencies of all definitions of a symbol, so a bare `config POWEROFF / default y` made the symbol
  exist everywhere. The first attempt did exactly that and MG24 failed to link (`z_sys_poweroff` undefined); the
  harness diff showed `POWEROFF` and the page size on every config. A bare choice default (`USBD_LOG_LEVEL_CHOICE`)
  does not have this problem: the harness diff showed no `USBD` line in any of the 97 configs, and the debug
  build still resolves to `USBD_LOG_LEVEL_WRN=y`.
- `BOOT_RSA_PSA` / `BOOT_RSA_TF_PSA_CRYPTO_LEGACY` removed from `sysbuild/mcuboot.conf`: dead since
  `sysbuild.conf` pinned `SB_CONFIG_BOOT_SIGNATURE_TYPE_NONE` (an RSA-signed MCUboot would need a crypto backend
  chosen again).
- `SEGGER_RTT_BUFFER_SIZE_UP=1024` removed from the ThinkNode M1 and T-Echo `board.conf`: 1024 is Zephyr's
  default, so the line did nothing even in an RTT build.

Verified on the smoke set: all five warnings gone; `USBD`, the RSA and the RTT removal give no `.config` change
in any harness config. After the `depends on` correction (harness `wu136fix2`, configure-only): all 97 configs
equal to `wu136` as sets of lines (`POWEROFF=y` in the same 95, the page size in the same 17; only the position of
`CONFIG_POWEROFF` in `.config` moved), and the MG24 companion links again at its old size. Still accepted: `SETTINGS_FILE_PATH` (nRF52/ESP32 switch the file backend off after the common
conf sets it), `HW_STACK_PROTECTION` (ESP32 archs lack it), `MCUBOOT_UPDATE_FOOTER_SIZE` (injected by MCUboot's
sysbuild into companions without an image manager), `BT_USER_PHY_UPDATE` (classic ESP32), and the role drops on
BT-off repeaters.

**2026-10-22, `c136c73d7be` -> `b70dbaf045e` (`v4.5.0-rc2-403`, 403 commits).** No patch rebased; `0007`
(`drivers/spi/Kconfig`) and `0017` (`esp_wifi_drv.c`) were reverse-applied before `west update` because upstream
changed their files elsewhere, and re-applied unchanged at configure time. No source or conf change. hal_espressif
moved 6 commits, mcuboot to 2.5.0-rc2 (images +192 to +304 B, under 64 KB). Harness `wub70` is the new baseline.
Build-system-visible changes: `PM_STATE_SET_IRQ_UNLOCKED` no longer selected on Espressif (LLD 13 section 14),
`BT_HOST_CRYPTO` invisible where the controller has crypto (value unchanged), nRF54L ADC nodes carry
`#address-cells`/`#size-cells`. Procedure lesson: the nRF dtsi gaining two lines shifts every source-location
comment in the digested `zephyr.dts`, so a raw `--diff` is thousands of lines; strip `/* in ... */` comments
before reading it (a one-off script; candidate for `cfg_harness.py --diff`).

**2026-11-01, `b70dbaf045e` -> `0534e997eac` (`v4.5.0-962`, 1,124 commits).** `0003` rebased onto upstream's
explicit-header option (`4584d76c4d2`: `sx126x_set_configured_packet_params()` gained a third argument). No conf or
build-system change; record `westchanges/0534e997eac_2026-11-01.md`.

**2026-11-08, `0534e997eac` -> `f2c2b38702d` (`v4.5.0-1996`, 1,034 commits).** Upstream `eee6a309582` added SX1268
and LLCC68 to the native SX126x driver: `is_sx1261` became `enum sx126x_variants variant`, `SX126X_INIT` takes a
node id, and `SX1268 || LLCC68` joined the `LORA_MODULE_BACKEND_NATIVE` `depends on`. `0001` re-appends LR1110 and
LR2021 after them; `0003` moves `.lna_bypass` into the node-id macro and tests `variant` where it tested
`is_sx1261`. One conf change: `CONFIG_BT_HCI_ACL_FLOW_CONTROL=n` in `esp32c3s3_common.conf`, because upstream
`6822f5c87ad` defaults it on for Espressif BLE and the V3 companion overflowed dram0 by 640 B (LLD 08 section 24).
No build-system change. The upstream `rak4631` now always selects `BOARD_EARLY_INIT_HOOK`
(UICR `REGOUT0` to 3.3 V); the upstream `wio_tracker_l1` gained a `charger` node our overlay keeps (no driver, as
`CHARGER` is off). Procedure lesson: with `core.autocrlf=true` in `zephyr/`, a regenerated patch is written with
CRLF line endings; convert it back to LF before committing. Record `westchanges/f2c2b38702d_2026-11-08.md`.

**2026-11-11, `f2c2b38702d` -> `3a7ed4fcd55` (`v4.5.0-2617`, 621 commits).** No patch rebased: `0004 0007 0010
0017` were reverse-applied for `west update` and re-applied unchanged. No build-system change; one comment added to
`esp32c3s3_common.conf`. Build-visible: upstream `3f5d4c43bcb` makes Espressif's `BT_HCI_ACL_FLOW_CONTROL` default
depend on `BT_BUF_ACL_RX_SIZE >= 255`, so at our 251 it is now off on the classic ESP32 and C6 companions too (LLD 08
section 24); this also makes the `xiao_esp32c6` companion link again, which had overflowed sram0 by 640 B since the
2026-11-08 pin. hal_espressif `f1839b5c79` makes the S3/C3 BLE controller read its feature set from Kconfig (no 3.75
ms intervals unless `ESP32_BT_CTLR_LE_MIN_CONN_INTERVAL=y`). Procedure lesson: `west update <project>` is refused
for a project that comes in through `import:` (hal_espressif); use plain `west update`. Record
`westchanges/3a7ed4fcd55_2026-11-11.md`.

**2026-11-12, `3a7ed4fcd55` -> `54b1e23b9ce` (`v4.5.0-2730`, 113 commits).** No patched file moved (only a
documentation change in `device.h`), so nothing was reverse-applied and no patch rebased; no module moved. No build
change. Build-visible: `west flash --no-reset` on ESP32 now really leaves the chip in the ROM loader (`--after
no-reset`, upstream `861372f6e13`); before, esptool's default hard reset ran anyway. An old-pin pass of the V3 and C6
companions gave identical memory figures at both pins. Record `westchanges/54b1e23b9ce_2026-11-12.md`.

**2026-11-15, `54b1e23b9ce` -> `7cd4b562b30` (`v4.5.0-2961`, 231 commits).** `0003` reverse-applied for `west update`
and rebased: upstream `5728464cb87` makes `sx126x_set_rf_path()` call `sx126x_hal_set_rf_switch()` with or without
`dio2-tx-enable`, which `0003` did inline in a DIO2 branch. The branch is dropped for upstream's call (same GPIO writes),
our `lna_bypass` block stays; new preamble section. No conf or build-system change. hal_nordic moved to nrfx 4.7.1.
Build-visible: ESP32 UART pads leave the sleep switch instead of being held in light sleep (LLD 13 section 16);
`b10607abb31` grows `spi_esp32_transfer` in IRAM by 40 B (S3 companions lose 40 B of dram0); the ESP32 runner takes
the common `--baud-rate` (`--esp-baud-rate` is a deprecated alias). `uart_esp32.c` joins the WEST_UPDATE path list.
Record `westchanges/7cd4b562b30_2026-11-15.md`.

**2026-11-23, `7cd4b562b30` -> `7f9eaeaab7a` (`v4.5.0-4059`, 1,098 commits).** `0003 0007 0010 0017` reverse-applied
for `west update`. `0017` retired (upstream `30ccc940f63` is the same never-block RX fix); `0003` rebased over
upstream's `sx126x_clear_device_errors()` (textual conflict, our lines unchanged, new preamble section); `0007` and
`0010` unchanged. Build-visible: the Espressif SoC Kconfig rename and removal, migrated in our confs, `Kconfig`,
`Kconfig.psram` and `main_companion.cpp`, with the sysbuild flash-size block removed (§21); the ESP32 Wi-Fi driver's
own station reconnect, now default on, which `ZephyrWiFiStation.c` leaves to the driver (LLD 08 §26). hal_espressif
moved 16 commits. An old-pin pass of the V3 and C6 companions puts the bump at +72 B dram0 / +288 B sram0 (V3
1,144 B free, C6 1,232 B). Record `westchanges/7f9eaeaab7a_2026-11-23.md`.

**2026-11-30, `7f9eaeaab7a` -> `add26c03d61` (`v4.5.0-5408`, 1,349 commits).** `0003 0007 0010` reverse-applied for
`west update`; `0007` and `0010` unchanged. `0003` rebased onto upstream's shared LoRa operation handling
(`drivers/lora/native/common/lora_radio.c`, ADR 0016, LLD 03 §32): it now also owns `sx126x/CMakeLists.txt`, which
builds the new `patches/zephyr-new/drivers/lora/native/sx126x/sx126x_zc.c`, and the new `0021-lora-radio-hooks` owns
`lora_radio.{c,h}` (12 patches, 31 files, one owner each). The host tests extract the RX gate and the ZephCore
operations from `sx126x_zc.c` instead of the patch. Build-visible: upstream's dedicated network work queue and TCP
SACK (+1,940 B DRAM) broke the V3, Wireless Tracker and C6 companion links; both are off in the four network
fragments (LLD 08 §27). Old-pin pass from the same source: the bump then costs 48 B (V3, 800 B free), 40 B (Wireless
Tracker, 1,040 B) and 256 B (C6, 672 B); every SX126x build saves 128 B of RAM. Record
`westchanges/add26c03d61_2026-11-30.md`.

**2026-12-13, `add26c03d61` -> `e642f1831c7` (`v4.5.0-7798`, 2,390 commits), in two steps.** PR 130 (Marek Matej)
moved the pin to `1b0463223f6` (2,379 commits) and ported `0003 0007 0019 0021` to upstream's reworked native LoRa
operations (LLD 03 §35); this run took it 11 commits further. Before `west update` the pre-PR patch stack was
reverse-applied whole, then `0007` alone for the second step (upstream `6726c5c91bb` touched `drivers/spi/`); every
patch re-applied unchanged (12 patches, 32 files, one owner each). Build-visible: `DEVICE_DT_CLASS_CHECK` (the
`zephcore,mono-tft` binding now includes `display-controller.yaml`, PR 130), the 0-terminated display pixel-format
table, `I2C_TRANSFER_TIMEOUT_MS` back to 500 on `SENSOR` boards (upstream `2d9e2084352` guarded the ST shield
default), `UART_NRFX_UARTE_POLL_OUT_WAIT=y`, `SPI_ESP32_DMA_BUF_SIZE=512` and `NET_ARP_PENDING_MAX=3`; the ESP32 SPI
bitstream helpers in IRAM cost the four no-PSRAM Wi-Fi companions 10 contacts each (PR 130). hal_espressif moved 21
commits (esptool 5.7.0 in its requirements), hal_silabs 1, mcuboot to 2.5.2. Old-pin pass at `1b0463223f6` from the
same source: 26 configurations, memory figures and every `.config` identical at both pins, so the last 11 commits
cost nothing. Benched 2026-12-14 on the LR1110, SX1262 (ESP32-S3) and LR2021, A/B against the pre-PR images: no
difference (LLD 03 §35). Record `westchanges/e642f1831c7_2026-12-13.md`.

**2026-12-21, `e642f1831c7` -> `69b0171c042` (`v4.5.0-9360`, 1,562 commits).** `0003 0009 0021` reverse-applied for
`west update`. Upstream `8f30dfc72ac` put SX126x sleep under device runtime PM and removed `wake()`/`sleep()` from
`lora_radio_ops`: `0003` and `0021` rebased, the LR11xx/LR20xx ops moved to `idle()`, upstream's `rx_continuous`
left out after an A/B (LLD 03 §35). The input API change (`22cc121493f`, `8ab0eecc4eb`) broke both input drivers
of ours (LLD 11 §24). Stale tree edits of the retired `0004` (`sx12xx_common.c`) and of the loramac-node module patch
(`sx1276.c`) were still applied, unused by any build, and were restored to upstream: a patch deleted from
`patches/` is not reverted by the applier. 15 configurations built, no new Kconfig warning. Modules moved:
hal_silabs, hal_stm32, hal_xtensa, lvgl and others not on our path. Benched on the RAK4631 and XIAO ESP32-S3
companions. Record `westchanges/69b0171c042_2026-12-21.md`.

**2026-12-27, `69b0171c042` -> `475e3623431` (`v4.5.0-9915`, 555 commits).** `0023` deleted: upstream `91fd82bee2d` has the
same fix (LLD 08 §29); its host tests `UNIT-ESPUSB-001..003`, which extracted the function from the patch, went with it.
`0007` and `0010` reverse-applied for `west update`, re-applied unchanged (12 patches, 33 files, one owner each). Upstream
`ca4d48e764f` changed the shared Espressif partition tables: `storage_partition` 192 to 256 KB, `sys_partition` to `0x1e000`,
`coredump_partition` to the last 64 KB, `boot_partition` 64 to 120 KB. Every ESP32 board of ours defines `lfs_partition` and
`storage_partition` itself, so no stored data moves (checked in the devicetree of all of them). The inherited `boot_partition`
node now overlaps `slot0` at `0x10000`; the build and the loader use only its offset, so it was left alone, and MCUboot's
real limit is still 64 KB. 22 images built, every other board configured in both roles, no new Kconfig warning. Memory against an
old-pin pass of the same source: nRF52 companions +720 B flash, S3 +250 to +550 B dram0, C6 companions 8.7 KB less.
Record `westchanges/475e3623431_2026-12-27.md`.

**2026-12-29, `475e3623431` -> `96283452d1f` (`v4.5.0-9982`, 67 commits).** No patch, module, conf or source change. The only
code on our path is the Bluetooth host: subscription handling in the GATT client, used by the Radiacode reader. Record
`westchanges/96283452d1f_2026-12-29.md`.


## 15. BLE OTA auto-include and the `ble_ota: false` capability (2026-10-26; LLD 08 §23, ADR 0011)

`CMakeLists.txt` adds `boards/common/ble_ota.conf` to `companion` builds when `SYSBUILD` is set (sysbuild passes
`-DSYSBUILD:BOOL=True` to the app image, and ZephCore's `sysbuild.conf` always enables MCUboot; the classic ESP32 was
left out until 2026-12-29) and the board's `zephcore.yml` does not say `ble_ota: false`. The capability is the only opt-out flag in
the manifest (the others are opt-in, default false); `cmake/zephcore_board.cmake` reads it by line match into
`ZEPHCORE_BOARD_NO_BLE_OTA`, and `board_manifest.py check` knows the key. Set on the four no-PSRAM WiFi companions
(Heltec V3, Wireless Tracker, LilyGo T-Lora C6, XIAO ESP32-C6), which overflow DRAM by 5.3-6.3 KB with it. This
widens design rule R4.2 (DESIGN.md): an auto-include may also switch on a feature that every capable board gets by
default.

## 16. `lbt_logging.conf` and the `+lbtlog` version (2026-11-09)

`CONFIG_ZEPHCORE_LBT_LOGGING` (Kconfig, `depends on ZEPHCORE_PACKET_LOGGING`) is set by `boards/common/lbt_logging.conf`,
listed after `packet_logging.conf`. `CMakeLists.txt` appends `+lbtlog` to the `FIRMWARE_VERSION` define when it is on,
so `ver`, the CLI and mctomqtt's status show a diagnostic image. The line the release workflow reads
(`set(ZEPHCORE_FIRMWARE_VERSION ...)`) and the BLE DIS revision are untouched; the suffix is applied after Kconfig, at
the `add_definitions()`. What the lines carry: LLD 03 §17.

## 17. Optional `board_init.c` (2026-11-11)

`CMakeLists.txt` compiles `boards/<platform>/<board>/board_init.c` when the board has one, found through
`zephcore_board_file` like `battery_curve.c` and `sd_quiesce.c`. It is for boot-time setup of board hardware that
has no Zephyr driver; the file registers itself with `SYS_INIT` and nothing calls into it. First user: the
T-Impulse Plus SGM41562 charger (LLD 10 §22).
Second user (2026-11-12): `rak3401_1watt` puts a RAK4631 core's onboard SX1262 to sleep (LLD 10 §25).

## 18. Patch 0009 gains `ssd16xx_deep_sleep()` (2026-11-12)

The e-paper deep sleep (LLD 11 §22) changes `drivers/display/ssd16xx.c` and `include/zephyr/display/ssd16xx.h`,
the files patch 0009 already owns, so it is folded into 0009 (one patch per file) under the same name: the
`westchanges/` notes refer to it by that name. `helpers/gps_guard.cpp` is compiled with
`target_sources_ifdef(CONFIG_ZEPHCORE_GPS_GUARD ...)` and always in the host tests.

## 19. Release workflow `build.yml`: the reasons (2026-11-12)

Moved out of the workflow's comments, which now say only what a step does (LLD 12 §19). The workflow parses to the
same YAML as before the move.

- **Trigger and concurrency.** Pushes to `master` only; PRs run the host tests alone. Runs queue
  (`cancel-in-progress: false`): `create-release` deletes the existing release before creating the replacement,
  so a run cancelled between the two leaves no release for that version, and two overlapping runs would race on
  the tag and on the `firmware-dist` force-push.
- **`prerelease`.** One env switch with two effects: the GitHub release gets `prerelease: true` (not "Latest", not
  in `/releases/latest`), and `publish-catalog` is skipped, so `firmware-dist` and its `catalog.json` keep the last
  normal release. Nothing is rolled back; the branch is just not pushed. Artifacts are still attached. It is easy
  to leave on `"true"` and silently ship nothing to the configurator: check it when cutting a release. The value is
  re-exported as a `create-release` output because `env` is not readable in a job-level `if:`.
- **Pins.** `runs-on: ubuntu-24.04`, not `ubuntu-latest`, which moved to Ubuntu 26 on 2026-10-19 and would have
  moved the cross toolchain under a release with no commit to point at. Third-party actions
  (`action-zephyr-setup`, `action-gh-release`) are pinned to commit SHAs, version in a trailing comment: a tag can
  be repointed upstream, and `action-gh-release` runs with `contents: write`. Bump SHA and comment together.
  First-party `actions/*` stay on major tags. Bumped 2026-12-08: checkout v7, setup-python v7, cache v6,
  download-artifact v8 (a digest mismatch now fails the download instead of warning), `action-gh-release` v3.0.5;
  `action-zephyr-setup` stays on v1.0.15 (v1.0.16 changes only Windows ccache handling).
- **Modules cache.** `setup-zephyr` compiles nothing (ccache off, or it would save an empty 512 MB entry) and is
  the only writer of the `modules` cache; build jobs restore only, so a tree a build patched in place is never
  saved back. Key: hash of `zephcore/west.yml`, which pins Zephyr and through its import the whole module set. The
  old per-SHA key wrote a multi-GB entry per push that was never read and evicted the rest of the 10 GB budget.
  No `restore-keys`: a near miss would restore modules at other revisions and `west update` would have to move
  HEAD in a tree our patches may have dirtied. The cache is restored before the Zephyr setup so `west update` is a
  no-op on a hit; the blob fetches run before the post-step save so the blobs ride along. `west blobs fetch`
  checks sha256 and skips present blobs, so the per-job fetches are no-ops on a hit and the safety net on a miss.
  A miss is self-healing (`west update` does the work).
- **ccache.** `ccache-cache-key: ${{ github.job }}`, plus `-${{ matrix.part }}` in a split job. The action's default key is the literal `default` with
  restore-key prefix `ccache-default-`, so all jobs shared one namespace (arm objects restored into xtensa jobs,
  near-zero hits) and each job's timestamped 512 MB save added a new entry: ~3 GB per push, which evicted the SDK,
  pip and module caches. The action prints stats only at setup and then zeroes them, hence the `ccache -s -vv`
  step at the end; read Hits/Misses there before raising `ccache-max-size` (default 512 MB per part; until the split
  of 2026-12-29 `build-nrf` and `build-esp32-companions` filled it and evicted inside one run).
- **Firmware handoff is an artifact.** A cache restore misses silently (`fail-on-cache-miss: false`), so an
  entry evicted mid-run once made a release publish an incomplete firmware set and `publish-catalog` force-push a
  matching incomplete `catalog.json` to the live configurator feed. Artifacts are run-scoped, cannot be evicted,
  and `if-no-files-found: error` fails loudly; `retention-days: 1` (the merged set is re-uploaded and attached to
  the release), `overwrite: true` so a re-run does not trip "artifact already exists". Both consumers check the
  file count before publishing.
- **Release tag.** The firmware version string from `zephcore/CMakeLists.txt`, not a timestamp: it is also the
  catalog's version key, which the configurator compares with what a device reports. Pushing again without a bump
  replaces that release: the old release and tag are deleted first, because asset names embed the commit hash and
  `action-gh-release` only overwrites same-name assets (a rebuild would add ~100 assets beside the old ones and
  leave the tag on the old commit).
- **Sequential asset upload (2026-12-08).** `action-gh-release` starts every asset upload at once by default. With
  170 assets (1.19.0) that tripped GitHub's secondary rate limit (more than 100 concurrent requests): attempts 1
  and 2 of run 47850415684 failed in `create-release` with all builds green, and because the replace step deletes
  the partial release, each re-run re-uploaded the whole set and spent more of the hourly budget. `preserve_order:
  true` uploads one asset at a time; the upload takes longer, and nothing else changes. Upstream MeshCore uses the
  same action with parallel uploads and stays under the limit by publishing companion, repeater and room server as
  separate tagged releases, each with fewer assets; its per-board build matrix has nothing to do with the upload.
- **Release notes.** `releasenotes/RELEASE_NOTES_<version>.md` is the body; a missing file only warns.
- **`publish-catalog`.** Release assets have no CORS header, so the browser flasher at apps.meshamerica.com cannot
  fetch them. The firmware and a generated `catalog.json` are force-pushed to the orphan branch `firmware-dist`:
  firmware via jsDelivr, catalog via raw.githubusercontent (`docs/PROVIDER_CATALOG.md`).
- **Job split.** nRF, ESP32 companions, ESP32 repeaters, Linux (`native_sim` cross-built: femtofox ARMv7-A,
  rak6421 / rak6421_pi5 aarch64) and SWD-only ARM (nRF54L15, MG24, STM32WL: no USB device, bare `zephyr.hex`,
  download-only tiles; small, one toolchain). Compile-only roles (KISS) are in LLD 12 §17.
- **Parts (2026-12-29).** A job built its images one after another and the release waited for the slowest (1.19.1:
  build-nrf 51 min of a 60 min run). Now nRF runs as 6 parts, the two ESP32 jobs as 5 each and SWD as 2: with Linux
  19 jobs, one below the 20 a free account runs at once. `build.sh <group> <part>/<parts>` builds a run of
  consecutive manifest rows, so the roles of a board share a ccache, and the last part, which also compiles the
  unpublished roles, never has more rows than the others. The formatter and device art ship with nRF part 1 only,
  because `create-release` merges the artifacts in parallel. To re-split, change the `part` list alone; the total
  comes from `strategy.job-total`. Every part sets up Zephyr itself (2 to 3 min, mostly cache restores), so more
  parts gain less and less. Checked with stubbed build tools: old and new matrix give the same 88 west commands and
  the same 196 files, none twice.
- **Timeout (2026-12-29).** 30 min on `setup-zephyr` and every build job, `fail-fast: false` on the split ones. In run
  52515991904 one runner took over an hour on apt packages (179 MB) that its sibling fetched in 4 s, and with
  GitHub's default of 6 h nothing would have ended it. A timed-out part can be re-run alone; the others keep their
  artifacts for a day (`retention-days: 1`). `create-release` has no timeout: it deletes the old release first, so a
  cut there could leave none.

## 20. Build from the real path: a junction misplaces the Xtensa arch library (2026-11-13)

`D:\zephcore` is a junction to `P:\src\zephcore`. Built through `D:`, CMake has `ZEPHYR_BASE = D:/zephcore/zephyr`
but the Xtensa arch sources resolve to `P:/src/zephcore/zephyr/arch/xtensa/core`. Zephyr names a library from its
path relative to `ZEPHYR_BASE`; outside it the name is the mangled full path, so the library becomes
`libP____src__zephcore__zephyr__arch__xtensa__core.a` instead of `libarch__xtensa__core.a`. It was the only
library affected. The Espressif linker scripts (`soc/espressif/*/default.ld`) place
`*libarch__xtensa__core.a:(.literal .text …)` in `.iram0.text`; with the mangled name that rule matches nothing and
the arch `.text` (window spill, context switch helpers) goes to flash (`0x42030000` on the Station G2).

Before upstream `f43453290df` (2026-09-28) this was silent: arch code ran from flash, with a latent crash whenever
the cache is off. Since then `_DoubleExceptionVector` does `call0 xtensa_triple_fault_breadcrumb`, which
`--longcalls` emits as L32R + CALLX0 with its literal in `.DoubleExceptionVector.literal`, placed after the
vectors. ld can relax it back to a direct CALL0 only when the target is in range. With the breadcrumb in flash it
is not, so every ESP32 app built through the junction fails with "dangerous relocation: l32r: literal placed after
use". Built from `P:\src\zephcore`, the same unpatched tree links: library `libarch__xtensa__core.a`,
breadcrumb in IRAM at `0x40378c44`, vector disassembles to a direct `call0`.

Rejected: a Zephyr patch (`_call0`, or `.begin no-longcalls`, which SDK 1.0.1's GAS ignores). It cannot help,
because the breadcrumb is still out of CALL0 range from flash, and it would hide the misplacement. Rule: build
from the real workspace path, never through a junction or `subst`.

Update 2026-11-19: the workspace is back at `D:\zephcore` as a plain directory; `P:\src\zephcore` is gone and
nothing in the workspace root is a junction, so building from `D:\zephcore` is the real path and the rule is met.
The text above stays as the record of why.

## 21. Espressif Kconfig names; ESP32 flash size comes from the DTS (2026-11-23, Zephyr pin `7f9eaeaab7a`)

Upstream `e9d59d3359e` renamed the symbols defined under `soc/espressif` to SoC-scope prefixes: family-wide options
are `SOC_FAMILY_ESPRESSIF_*`, single-series ones `SOC_<soc>_*`. The old names stay as deprecated options in
`soc/espressif/common/Kconfig.deprecated` (setting one away from its default selects `DEPRECATED`, a warning).
`2df3206cc86` removed the options nothing read, with no replacement, among them the flash-size choice
`ESPTOOLPY_FLASHSIZE_*` and the PSRAM type choice. ZephCore now uses the new names only:
`SOC_FAMILY_ESPRESSIF_SPIRAM` (`Kconfig.psram` default from the `psram0` size, the conditions in `Kconfig`, the
PSRAM placement of `CompanionMesh` in `main_companion.cpp`), `SOC_FAMILY_ESPRESSIF_SPIRAM_MODE_OCT` (S3R8 boards),
`SOC_FAMILY_ESPRESSIF_FLASH_MODE_DIO` (PICO-D4 boards) and `SOC_FAMILY_ESPRESSIF_USB_SERIAL_JTAG_ENABLED`
(`esp32s3_usb.conf`). A deprecated name used as a condition would have been the silent failure: the alias is a
plain bool with no default, so a test of `ESP_SPIRAM` reads `n` on a board that only sets the new symbol.

The flash-size settings were inert before the rename. `soc/espressif/common/CMakeLists.txt` writes the image
header's flash size from the devicetree `flash0` `reg` (`dt_reg_size`), for the app and for MCUboot, and the
hal_espressif uses of the Kconfig choice are for 32 MB and larger parts only. So `CONFIG_ESPTOOLPY_FLASHSIZE_<n>MB`
in `esp32_common.conf` and nine `board.conf` files, and the `sysbuild/CMakeLists.txt` block that copied it into
MCUboot through `mcuboot_flashsize_{8,16}mb.conf`, changed nothing; all removed. `sysbuild/mcuboot.conf` still
reaches MCUboot by sysbuild's own `sysbuild/<image>.conf` rule. Checked on the built images: the header's size
nibble is 16 MB on Station G2 and 8 MB on the V3, Wireless Tracker and XIAO S3, as before. A board's flash size is
therefore its DTS `&flash0 { reg = ... }`; `build.sh` already takes the merged image's size from the DTS
(`scripts/dts_flash_size.py`). Record `westchanges/7f9eaeaab7a_2026-11-23.md`.

## 22. `radiacode.conf`: Bluetooth back on a server, central only (2026-12-13)

The role fragments set `CONFIG_BT=n`. `boards/common/radiacode.conf`, appended after `repeater.conf` or
`room_server.conf`, turns it back on with `BT_CENTRAL` and `BT_GATT_CLIENT`, and turns off what
`zephcore_common.conf` sets for the companion's peripheral (`BT_PERIPHERAL`, `BT_SMP`, `BT_SETTINGS`), then sets
`CONFIG_ZEPHCORE_RADIACODE` (depends on those and on a server role; selects `BT_GATT_AUTO_DISCOVER_CCC`). The
common file's SMP and bonding lines then warn as unmet dependencies, as they already do in every server build. No
`zephcore.yml` row builds it, so `build.yml`'s nRF "compile-only roles" step builds a RAK4631 repeater with it.
LLD 10 §32.

## 23. The GDFU package of ESP32 repeaters (2026-12-22, PR #140; LLD 08 §30, ADR 0021)

- **Gate.** `CONFIG_ZEPHCORE_GDFU` is `default y` and depends on a server role, `MCUBOOT_IMG_MANAGER`,
  `LORA_SX126X_NATIVE`, `SOC_FAMILY_ESPRESSIF_ESP32` and `HWINFO`; it selects `LORA_GFSK` and `CRC`. The SoC family is a
  real capability here: the inflater is the one in the ESP32 ROM (`miniz.h`). In practice it is on in S3/C-series
  repeaters, whose `wifi_ota.conf` sets `IMG_MANAGER`; room server and sensor builds have no image manager.
- **Board ID.** `CMakeLists.txt` takes the first three hex digits of the MD5 of `CONFIG_BOARD` and passes
  `ZEPHCORE_GDFU_FWID=0xE<digits>` to `gdfu_target.c` alone. The package carries the same number as its SoftDevice ID
  (`--sd-req`). Renaming a board changes its ID, so nodes on the old name refuse the new package. No two of the 45
  board directories collide (checked 2026-12-22); nothing checks it at build time.
- **Package.** The `gdfu_zip` target runs `scripts/gdfu_compress.py` on `zephyr.signed.bin` (zlib level 9, padded with
  0xFF to a multiple of 4), then `adafruit-nrfutil dfu genpkg` into `zephyr.gdfu.zip`. Without `adafruit-nrfutil` on
  the path the package is not built and the configure log says so.
- **Release.** `build.sh` ships it as `<stem>-gdfu.zip` when the build's `.config` has `CONFIG_ZEPHCORE_GDFU=y`. The copy
  fails the job if the zip is missing; `requirements.txt` installs `adafruit-nrfutil` in every release job.

## 24. AES tables in flash for every build (2026-12-24, audit 05 item 6.2.1)

`CONFIG_MBEDTLS_AES_ROM_TABLES=y` is in `zephcore_common.conf`; `stm32wl_common.conf` no longer sets it. Without it the
tf-psa-crypto AES computes 8.7 KB of tables into RAM at the first use. Zephyr's Bluetooth host and crypto imply the
option, so companions already had it and are unchanged; every build with Bluetooth off computed the tables.
`MBEDTLS_AES_FEWER_TABLES` defaults to on with it (one table instead of four, three rotations more per lookup).

| Build | RAM | Flash |
|---|---|---|
| rak4631 repeater | 86,300 -> 77,532 (-8,768) | +2,104 |
| rak4631 room server | 85,980 -> 77,212 (-8,768) | +2,088 |
| xiao_esp32s3 uplink repeater | 364,632 -> 355,888 (95.8 -> 93.5 % of DRAM) | +2,592 |

The audit's +8,200 B of flash was measured without `FEWER_TABLES`. The cost in time was not measured; Bluetooth builds
have run with it all along.

## 25. A deleted patch is undone (2026-12-24, audit 05 item 4.9)

`zephyr_patches.cmake` only ever looked at the patches that exist, so a patch removed from `patches/zephyr` stayed applied in
every workspace that had it (0004 did). The stamp file now lists the files the patch set touches after the hash. When the set
changes, a file that is on the old list, not on the new one, and differs from HEAD is reset to HEAD with a warning. Files no
patch ever touched are left alone, local edits included. A stamp from before has one line; it gets its list at the next
configure that finds it matching. If every patch goes at once the function still returns early and resets nothing.

Checked with the real module on a scratch repository: apply, skip, old stamp, patch deleted (its file restored, an edited unrelated
file kept), patch back, file reset by hand.

## 26. Own drivers out of the Zephyr tree (2027-01-01, ADR 0030)

`patches/zephyr-new/` and `cmake/zephyr_new_files.cmake` are gone. What they copied into Zephyr is now a module in this
repository. Older sections and other LLDs keep the old paths in dated text; they map like this:

| Was `patches/zephyr-new/...` | Now `zephcore/...` |
|---|---|
| `drivers/lora/{lr11xx,lr20xx}/` | `drivers/lora/{lr11xx,lr20xx}/` |
| `drivers/lora/native/common/lora_radio_zc.{c,h}`, `drivers/lora/native/sx126x/sx126x_zc.{c,h}` | `drivers/lora/` |
| `drivers/{spi,gpio}/*_native_linux*`, `Kconfig.native_linux` | `drivers/{spi,gpio}/`, `Kconfig` |
| `drivers/entropy/fake_entropy_native_sim.c` (overwrote upstream's) | `drivers/entropy/entropy_native_linux.c` |
| `include/zephyr/drivers/lora/`, `dts/bindings/` | the same under `zephcore/` |

- **Discovery.** west lists the manifest project among the modules, so `zephcore/zephyr/module.yml` is found with no
  `ZEPHYR_EXTRA_MODULES`, in the application and in MCUboot. That gives MCUboot's devicetree pass the LR1110 and LR2021
  bindings; the patches still have to be applied from `sysbuild/CMakeLists.txt` first (`lna-bypass-gpios`, `0003`).
- **Backend choice.** `0001` also added the LR1110 and LR2021 to the dependencies of `LORA_MODULE_BACKEND_NATIVE`.
  `drivers/lora/Kconfig` does it by defining the symbol a second time in the same named choice; the dependencies of the two
  definitions are ORed.
- **Include path.** Upstream's `sx126x.h` (through `0003`) includes `lora_radio_zc.h` and `sx126x_zc.h`, so `drivers/lora` is a
  global include directory. The module's libraries take `lora_radio.h`, `sx126x.h` and `spi_context.h` from
  `${ZEPHYR_BASE}/drivers/...`, which are private headers of Zephyr.
- **Entropy.** The Linux presets set `&rng` to `zephcore,native-linux-rng` in `linux_common.overlay`. A `native_sim` build without
  that overlay would get Zephyr's seeded test generator, and with it predictable identities; the overlay is paired with
  `linux_common.conf`, which CMake adds to every `native_sim` build.
- **Old workspaces.** A copy left in the Zephyr tree would shadow the module's headers. `zephyr_patches.cmake` reads the old
  `.zephcore_new_files.list`, removes the untracked copies, restores the tracked one and deletes the list.
- **Dropped patches.** `0001`, `0007`, and `0006` (`blobs.py`): `zephyr_module.py` sets `click-through` to False when a blob does not name
  it, since `9fa30fc2bfe` (2026-02-03).

**Checked 2027-01-01** against builds from before the move: RAK4631, T1000-E, LoRa-E5 and TTGO LoRa32 companions, Pro Micro LR2021,
XIAO nRF54L15 and Heltec V4.3 repeaters, ThinkNode M9 companion. Same `.config` (plus `ZEPHYR_ZEPHCORE_MODULE`), same devicetree, same
functions and objects with the same sizes; the three MCUboot images and the TTGO image are byte-identical, the others differ in link order. Host
tests 382/382. The Linux image (`rak6421_pi5`, x86-64 host) runs and opens `/dev/urandom`. On the bench (companions, 869.413 MHz, 2 dBm): T1000-E (LR1110), RAK4631 (SX1262) and LR2021 EVK
LM20A flashed over 1.19.2, settings and contacts kept; direct messages between all pairs 18/18 acknowledged with rxduty 0 and
12/12 with rxduty 1, round trips as on 1.19.2. No ESP32 was flashed. glibc 2.43 (Ubuntu
newer than CI's 24.04) has a struct field named `__unused`, which Zephyr's macro breaks in C++: a local Linux build there needs
`-fpermissive`, before this change too.

## 27. Patch 0008 dropped; what is left (2027-01-01)

`0008` made the flash simulator name its file `meshcore_settings_<hostname>.bin`. `adapters/transport/linux_native_flash_file.c` does it from
outside now: a host-side task (`PRE_BOOT_1`) builds `--flash=<that name>` and hands it to `nsi_register_extra_args()`, whose options are
parsed before the command line. So `--flash=<path>` still wins, and a reboot (`execv` with the original arguments) gets the
default again. Checked on x86-64 under WSL: a file made by the old build is found by the new one with its identity, and the other way round;
`--flash=`, `--flash_erase` and an empty directory behave as before; no `flash.bin` appears.

Nine patches are left. `0005` (GNSS) was read for the same purpose and stays: its parts hang together with the GPS manager (sentence
count for the liveness probe, module version, dynamic model), and the removed PM hooks matter because `ZephyrGPSManager` runs
`PM_DEVICE_ACTION_RESUME` on the GNSS device at boot, which would run the driver's script. Only the `$BDGSV` line is a generic fix.

Drafts for Zephyr (`0010`, `0019`, `0022`, `0024`, `$BDGSV`), with what to know before sending each: the maintainer's notes.
