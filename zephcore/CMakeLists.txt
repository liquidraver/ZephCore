# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.20.0)

# ============================================================================
# Zephyr Patch Auto-Apply
# ============================================================================
# patches/zephyr/*.patch    — unified diffs applied via `git apply` at configure time
# patches/modules/*/*.patch — the same, for west modules (hal_espressif)
#
# Implemented in cmake/zephyr_patches.cmake, included below and from
# sysbuild/CMakeLists.txt. ZephCore's own drivers are not patched in: they are a
# Zephyr module (zephyr/module.yml, drivers/).

# Resolve target directories before find_package(Zephyr)
get_filename_component(ZEPHYR_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../zephyr ABSOLUTE)
get_filename_component(MODULES_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../modules ABSOLUTE)

# Apply patches. Shared with sysbuild/CMakeLists.txt, which must do the same
# before MCUboot's devicetree pass — see the module for why.
set(ZEPHCORE_SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR})
set(ZEPHCORE_ZEPHYR_DIR ${ZEPHYR_DIR})
set(ZEPHCORE_MODULES_DIR ${MODULES_DIR})
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/zephyr_patches.cmake)

# Custom board root: boards/<mcu>/<board>/ discovered via BOARD_ROOT
list(APPEND BOARD_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

# Single source of truth for the firmware version string (vMAJOR.MINOR.PATCH-zephyr).
# This exact string is what the device reports, what the BLE Device Information
# Service advertises (CONFIG_BT_DIS_FW_REV_STR, generated from it below), what the
# GitHub release is tagged/named, and what the Mesh America catalog uses as its
# version key. The release workflow reads this line directly — keep its form.
set(ZEPHCORE_FIRMWARE_VERSION "1.19.3-zephcore")

# ========== Helpers ==========
# Append FILE to the overlay list once, keeping its FIRST position. Position is
# precedence in devicetree, so a re-append would silently move an overlay later
# and let it override things it was never meant to.
function(zephcore_add_overlay FILE)
    if(EXISTS "${FILE}" AND NOT "${FILE}" IN_LIST ZEPHCORE_OVERLAYS)
        set(ZEPHCORE_OVERLAYS ${ZEPHCORE_OVERLAYS} "${FILE}" PARENT_SCOPE)
    endif()
endfunction()

# Append a conf to the chain as given (a missing file stays Zephyr's error to
# report), plus its same-named .overlay if one exists, so a variant can ship
# Kconfig and devicetree changes together (no_display.conf + no_display.overlay).
# The overlay lookup resolves relative paths against the app source dir: CMake's
# EXISTS does not, and a skipped pairing once dropped the SX1262 node from a
# native-Linux preset.
function(zephcore_add_conf FILE)
    set(ZEPHCORE_CONFS ${ZEPHCORE_CONFS} "${FILE}" PARENT_SCOPE)
    if(NOT IS_ABSOLUTE "${FILE}")
        set(FILE "${CMAKE_CURRENT_SOURCE_DIR}/${FILE}")
    endif()
    string(REGEX REPLACE "\\.conf$" ".overlay" _ov "${FILE}")
    if(EXISTS "${_ov}" AND NOT "${_ov}" IN_LIST ZEPHCORE_OVERLAYS)
        set(ZEPHCORE_OVERLAYS ${ZEPHCORE_OVERLAYS} "${_ov}" PARENT_SCOPE)
        message(STATUS "  [auto-pair] ${FILE} → ${_ov}")
    endif()
endfunction()

# ========== User input ==========
# The confs/overlays the user asked for, kept apart from what we derive so that
# a reconfigure without --pristine starts from the same input instead of from
# our own previous output (which used to get the auto chain prepended again).
# A value different from the one we last wrote is new user input.
foreach(_kind CONF_FILE DTC_OVERLAY_FILE)
    if(NOT DEFINED ZEPHCORE_WRITTEN_EXTRA_${_kind}
       OR NOT "${EXTRA_${_kind}}" STREQUAL "${ZEPHCORE_WRITTEN_EXTRA_${_kind}}")
        set(ZEPHCORE_USER_EXTRA_${_kind} "${EXTRA_${_kind}}" CACHE INTERNAL "")
    endif()
endforeach()
set(ZEPHCORE_USER_CONFS "${ZEPHCORE_USER_EXTRA_CONF_FILE}")

# Under sysbuild the user's EXTRA_CONF_FILE goes to sysbuild, not the app, and
# BOARD is not set yet: recover both from the sysbuild cache.
if(NOT BOARD AND DEFINED SYSBUILD_CACHE AND EXISTS "${SYSBUILD_CACHE}")
    file(STRINGS "${SYSBUILD_CACHE}" _sysbuild_strings ENCODING UTF-8)
    foreach(_str ${_sysbuild_strings})
        if(_str MATCHES "^BOARD:STRING=(.+)")
            set(BOARD "${CMAKE_MATCH_1}")
        endif()
        if(_str MATCHES "^EXTRA_CONF_FILE:UNINITIALIZED=(.+)")
            list(APPEND ZEPHCORE_USER_CONFS "${CMAKE_MATCH_1}")
        endif()
    endforeach()
    message(STATUS "Sysbuild: BOARD=${BOARD} user confs=${ZEPHCORE_USER_CONFS}")
endif()

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/zephcore_board.cmake)

# ========== Build class ==========
# Role and debug class decide the auto-includes below, which have to be chosen
# before Kconfig exists. They are derived from the user's conf *names* (exact
# match, not substring) or from a -DCONFIG_ZEPHCORE_ROLE_* on the command line,
# and checked against the resolved Kconfig after find_package().
set(_user_conf_names "")
foreach(_c IN LISTS ZEPHCORE_USER_CONFS)
    get_filename_component(_n "${_c}" NAME_WE)
    list(APPEND _user_conf_names "${_n}")
endforeach()
if("observer" IN_LIST _user_conf_names OR CONFIG_ZEPHCORE_ROLE_OBSERVER)
    set(ZEPHCORE_BUILD_ROLE observer)
elseif("kiss_modem" IN_LIST _user_conf_names OR CONFIG_ZEPHCORE_ROLE_KISS_MODEM)
    set(ZEPHCORE_BUILD_ROLE kiss_modem)
elseif("room_server" IN_LIST _user_conf_names OR CONFIG_ZEPHCORE_ROLE_ROOM_SERVER)
    set(ZEPHCORE_BUILD_ROLE room_server)
elseif("sensor" IN_LIST _user_conf_names OR CONFIG_ZEPHCORE_ROLE_SENSOR)
    set(ZEPHCORE_BUILD_ROLE sensor)
elseif("forwarder" IN_LIST _user_conf_names OR CONFIG_ZEPHCORE_ROLE_FORWARDER)
    set(ZEPHCORE_BUILD_ROLE forwarder)
elseif("repeater" IN_LIST _user_conf_names OR CONFIG_ZEPHCORE_ROLE_REPEATER)
    set(ZEPHCORE_BUILD_ROLE repeater)
else()
    set(ZEPHCORE_BUILD_ROLE companion)
endif()
# Diagnostic overlays count as debug builds: on ESP32 they keep the USB port for
# the console and get debug_esp32.conf's console log backend.
set(ZEPHCORE_BUILD_DEBUG FALSE)
foreach(_n debug debug_esp32 hangdebug gps_debug)
    if(_n IN_LIST _user_conf_names)
        set(ZEPHCORE_BUILD_DEBUG TRUE)
    endif()
endforeach()

# ========== Config chain ==========
# Kconfig and devicetree share one precedence order, later wins:
#   zephcore_common → <platform>_common → esp32c3s3_common → version → board
#   → auto-included feature confs → user extras → (debug_esp32) → partitions.overlay
#
# board.overlay goes FIRST among overlays: it is the board's baseline, and the
# overlays paired with later confs (repeater/pm_esp32/esp32s3_usb/no_display/...)
# are deliberate per-role deviations from it. Until 2026-08-28 the overlay order
# was the opposite of the conf order, which broke esp32s3_usb.overlay's console
# reroute on boards that pick a console in board.overlay (heltec V4/V43, wireless
# tracker v2) and pm_esp32.overlay's SX1262 NSS sleep-hold on
# heltec_wireless_tracker.
set(ZEPHCORE_CONFS "")
set(ZEPHCORE_OVERLAYS "")
zephcore_board_file(ZEPHCORE_BOARD_OVERLAY board.overlay)
zephcore_add_overlay("${ZEPHCORE_BOARD_OVERLAY}")

set(_zc "${CMAKE_CURRENT_SOURCE_DIR}/boards/common")
set(_platform_conf_of_nrf52   ${_zc}/nrf52_common.conf)
set(_platform_conf_of_nrf54l  ${_zc}/nrf54l_common.conf)
set(_platform_conf_of_esp32   ${_zc}/esp32_common.conf)
set(_platform_conf_of_mg24    ${_zc}/mg24_common.conf)
set(_platform_conf_of_stm32wl ${_zc}/stm32wl_common.conf)
set(_platform_conf_of_linux   ${CMAKE_CURRENT_SOURCE_DIR}/boards/linux_native/linux_common.conf)
zephcore_add_conf(${_zc}/zephcore_common.conf)
if(ZEPHCORE_PLATFORM)
    zephcore_add_conf(${_platform_conf_of_${ZEPHCORE_PLATFORM}})
endif()
# ESP32-S3 and ESP32-C3 (shared BLE controller): overrides esp32_common.conf,
# stays below board.conf. Every S3 target carries the /esp32s3/ qualifier; the
# C3 boards are single-SoC and named without one (xiao_esp32c3).
if(BOARD MATCHES "/esp32s3/" OR BOARD MATCHES "esp32c3")
    zephcore_add_conf(${_zc}/esp32c3s3_common.conf)
endif()
# The BLE DIS firmware revision is Kconfig, so it is generated from the one
# version string above rather than kept by hand in a second place.
set(_version_conf "${CMAKE_BINARY_DIR}/zephcore_version.conf")
file(WRITE "${_version_conf}" "CONFIG_BT_DIS_FW_REV_STR=\"${ZEPHCORE_FIRMWARE_VERSION}\"\n")
list(APPEND ZEPHCORE_CONFS "${_version_conf}")
zephcore_board_file(ZEPHCORE_BOARD_CONF board.conf)
if(ZEPHCORE_BOARD_CONF)
    zephcore_add_conf("${ZEPHCORE_BOARD_CONF}")
endif()

# ---- 32 kHz clock accuracy for the BLE controller, every nRF board ----
if(ZEPHCORE_PLATFORM MATCHES "^nrf5")
    zephcore_add_overlay(${_zc}/nrf_lfclk.overlay)
endif()

# ---- Auto-included per-role features (ESP32 only today) ----
if(ZEPHCORE_PLATFORM STREQUAL "esp32")
    # CPU clock. Espressif parts idle in the tens of mA (WAITI gates the core
    # clock but leaves PLL/peripherals/RAM powered), so CPU frequency is a
    # first-order term in a battery node's draw — unlike nRF52, which already
    # idles at microamps. Every ESP32 build runs at 80 MHz, matching Arduino
    # MeshCore; hal_espressif derives ESP_DEFAULT_CPU_FREQ_MHZ from cpu@0, so no
    # module patch is needed. Every role, observers included: 80 MHz is the
    # lowest clock WiFi runs at and carries WiFi + TLS + MQTT
    # (docs/lld/13-power-management.md, section 12).
    zephcore_add_overlay(${_zc}/esp32_cpu_80mhz.overlay)
    message(STATUS "  ESP32 CPU: 80 MHz")

    # SoC temperature sensor (MCU temperature in telemetry, image-calibration
    # drift on LR11xx/LR2021): every role, every SoC that has the node. The
    # classic ESP32 (".../esp32/...") has neither the node nor a driver.
    if(NOT BOARD MATCHES "/esp32/")
        zephcore_add_overlay(${_zc}/esp32_coretemp.overlay)
    endif()

    # Light sleep: on boards that declare it. 80 MHz cuts the idle draw; light
    # sleep is what removes it (mechanism and requirements:
    # boards/common/pm_esp32.conf). Which boards qualify is a hardware fact
    # (the radio IRQ and button wake the SoC, pins are held, validated on
    # hardware), so the board declares it in its zephcore.yml:
    # `light_sleep: true` for the repeater, `light_sleep_companion: true` for the
    # companion. Two lines because they differ: a repeater sleeps by default, so
    # its line waits for validation on hardware (v4_r8, which only passes the
    # wiring test, stays undeclared); a companion sleeps only after
    # `powersaving on`, and its build costs about 4 KB of DRAM, which a WiFi +
    # BLE companion without PSRAM gives up in contacts
    # (docs/lld/13-power-management.md, section 13).
    if(ZEPHCORE_BUILD_ROLE STREQUAL "repeater" AND ZEPHCORE_BOARD_LIGHT_SLEEP)
        zephcore_add_conf(${_zc}/pm_esp32.conf)
        message(STATUS "  ESP32 light sleep: auto-enabled (repeater, board declares it)")
    elseif(ZEPHCORE_BUILD_ROLE STREQUAL "companion" AND ZEPHCORE_BOARD_LIGHT_SLEEP_COMPANION)
        zephcore_add_conf(${_zc}/pm_esp32.conf)
        message(STATUS "  ESP32 light sleep: auto-enabled (companion, board declares it; opt-in at run time)")
    endif()

    # WiFi OTA for repeaters: WiFi AP + HTTP server + MCUboot image management,
    # so these builds need --sysbuild.
    if(ZEPHCORE_BUILD_ROLE STREQUAL "repeater")
        zephcore_add_conf(${_zc}/wifi_ota.conf)
        message(STATUS "  WiFi OTA: auto-enabled (ESP32 repeater)")
    endif()

    # BLE OTA (MCUmgr SMP) for companions on MCUboot images: built with
    # --sysbuild, as every release is. A plain simple-boot build has no slot1; a
    # board without the DRAM opts out with `ble_ota: false` in its zephcore.yml
    # (docs/lld/08-connectivity.md, ADR 0011).
    if(ZEPHCORE_BUILD_ROLE STREQUAL "companion" AND SYSBUILD AND NOT ZEPHCORE_BOARD_NO_BLE_OTA)
        zephcore_add_conf(${_zc}/ble_ota.conf)
        message(STATUS "  BLE OTA: auto-enabled (companion, MCUboot)")
    endif()

    # WiFi companion (app over TCP beside BLE and USB) on boards whose
    # zephcore.yml declares `capabilities: wifi: true`: the ones with the RAM
    # for WiFi and BLE together. Companion only; the servers' WiFi is the
    # uplink / OTA, configured separately.
    if(ZEPHCORE_BUILD_ROLE STREQUAL "companion" AND ZEPHCORE_BOARD_WIFI
       AND NOT "wifi_companion" IN_LIST _user_conf_names)
        zephcore_add_conf(${_zc}/wifi_companion.conf)
        message(STATUS "  WiFi companion: auto-enabled (board declares wifi)")
    endif()

    # USB CDC-ACM companion transport on S3 boards whose board.overlay includes
    # esp32s3_usb_otg.dtsi (that include declares the cdc_acm_uart node the USB
    # companion call sites are compiled behind — see ZEPHCORE_USB_STACK in
    # src/main_companion.cpp). Lives here, not in build.sh, so a locally built
    # companion is the same firmware as the release. Companion only:
    # esp32s3_usb.conf enables the companion USB stack and its overlay moves the
    # console to uart0, which would strand a server role's CLI on GPIO43/44. Not
    # with serial_companion (COMPANION_SERIAL depends on !COMPANION_USB) and not in
    # debug builds (ESP32 has no RTT; the port must stay the log console).
    if(ZEPHCORE_BUILD_ROLE STREQUAL "companion" AND NOT ZEPHCORE_BUILD_DEBUG
       AND NOT "serial_companion" IN_LIST _user_conf_names
       AND NOT "esp32s3_usb" IN_LIST _user_conf_names
       AND ZEPHCORE_BOARD_OVERLAY)
        file(READ "${ZEPHCORE_BOARD_OVERLAY}" _board_overlay_text)
        if(_board_overlay_text MATCHES "esp32s3_usb_otg\\.dtsi")
            zephcore_add_conf(${_zc}/esp32s3_usb.conf)
            message(STATUS "  USB CDC companion: auto-enabled (board declares USB OTG CDC-ACM)")
        elseif(_board_overlay_text MATCHES "zephcore,companion-uart *=")
            # No USB OTG: the port is a USB-UART bridge or the USB Serial/JTAG
            # peripheral, which the board names as the companion's UART.
            zephcore_add_conf(${_zc}/serial_companion.conf)
            message(STATUS "  Wired companion: auto-enabled (board names a companion UART)")
        endif()
    endif()
endif()

# ---- User extras last, so they override everything above ----
foreach(_c IN LISTS ZEPHCORE_USER_CONFS)
    zephcore_add_conf("${_c}")
endforeach()

# ESP32 debug builds: debug.conf is nRF/SEGGER-RTT shaped — on ESP32 RTT yields
# no output (no J-Link; logs go out the UART console) and the deferred-log DRAM
# overflows the classic ESP32. debug_esp32.conf goes LAST so it wins over
# debug.conf (console backend, smaller buffers, trimmed companion arrays).
if(ZEPHCORE_PLATFORM STREQUAL "esp32" AND ZEPHCORE_BUILD_DEBUG
   AND NOT "debug_esp32" IN_LIST _user_conf_names)
    zephcore_add_conf(${_zc}/debug_esp32.conf)
    message(STATUS "  ESP32 debug: appended debug_esp32.conf (no RTT, smaller buffers)")
endif()

# User-supplied overlays (-DEXTRA_DTC_OVERLAY_FILE) win over everything derived
# above, like user confs do. Passed through as given — Zephyr resolves relative
# paths and reports a missing file — and moved to the end if already listed.
# (Before 2026-09-23 they went in FIRST, i.e. lowest precedence.)
foreach(_ov IN LISTS ZEPHCORE_USER_EXTRA_DTC_OVERLAY_FILE)
    list(REMOVE_ITEM ZEPHCORE_OVERLAYS "${_ov}")
    list(APPEND ZEPHCORE_OVERLAYS "${_ov}")
endforeach()

# Flash partitions last, even after user overlays: the SAME file is fed to the
# MCUboot image
# (sysbuild/CMakeLists.txt). App and MCUboot must share one flash map, otherwise
# MCUboot looks for the OTA image at a different address than the app writes it
# to and OTA silently reverts on reboot.
zephcore_board_file(ZEPHCORE_BOARD_PARTITIONS partitions.overlay)
zephcore_add_overlay("${ZEPHCORE_BOARD_PARTITIONS}")

set(EXTRA_CONF_FILE "${ZEPHCORE_CONFS}" CACHE STRING "" FORCE)
set(EXTRA_DTC_OVERLAY_FILE "${ZEPHCORE_OVERLAYS}" CACHE STRING "" FORCE)
set(ZEPHCORE_WRITTEN_EXTRA_CONF_FILE "${EXTRA_CONF_FILE}" CACHE INTERNAL "")
set(ZEPHCORE_WRITTEN_EXTRA_DTC_OVERLAY_FILE "${EXTRA_DTC_OVERLAY_FILE}" CACHE INTERNAL "")

message(STATUS "ZephCore config hierarchy:")
message(STATUS "  Board dir: ${ZEPHCORE_BOARD_DIR}")
message(STATUS "  Platform: ${ZEPHCORE_PLATFORM}  Role: ${ZEPHCORE_BUILD_ROLE}  Debug: ${ZEPHCORE_BUILD_DEBUG}")
message(STATUS "  EXTRA_CONF_FILE: ${EXTRA_CONF_FILE}")
message(STATUS "  EXTRA_DTC_OVERLAY_FILE: ${EXTRA_DTC_OVERLAY_FILE}")

# Upstream mbedTLS 4.x has unused-parameter warnings in ssl_misc.h / md.c that
# fail with -Werror. Disable fatal warnings for the vendored mbedtls build.
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(TF_PSA_CRYPTO_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(zephcore)

# The build-class guess made before Kconfig existed must match the role Kconfig
# actually resolved; otherwise the auto-included confs above were chosen for the
# wrong role (e.g. the ESP32 USB companion transport in a server build, which
# strands the serial CLI). Pass the role via boards/common/<role>.conf.
set(_kconfig_role companion)
foreach(_r repeater room_server sensor forwarder observer kiss_modem)
    string(TOUPPER "${_r}" _R)
    if(CONFIG_ZEPHCORE_ROLE_${_R})
        set(_kconfig_role ${_r})
    endif()
endforeach()
if(NOT _kconfig_role STREQUAL ZEPHCORE_BUILD_ROLE)
    message(FATAL_ERROR
        "ZephCore: Kconfig resolved role '${_kconfig_role}' but the build was "
        "classified as '${ZEPHCORE_BUILD_ROLE}' from EXTRA_CONF_FILE. Select the "
        "role with boards/common/${_kconfig_role}.conf (or -DCONFIG_ZEPHCORE_ROLE_*).")
endif()

# Build date and epoch, injected into every app TU. Both are day-granular so a
# reconfigure on the same day leaves every compile command unchanged and ccache's
# direct mode keeps hitting. The epoch is mesh time sync's "provably dead clock"
# floor (a local time below it is impossible for a running build); midnight UTC
# of the build day keeps that true. string(TIMESTAMP) honors SOURCE_DATE_EPOCH
# for reproducible builds.
string(TIMESTAMP ZEPHCORE_BUILD_DATE "%Y %b %d" UTC)
add_definitions(-DFIRMWARE_BUILD_DATE="${ZEPHCORE_BUILD_DATE}")
string(TIMESTAMP _now "%s" UTC)
math(EXPR ZEPHCORE_BUILD_EPOCH "${_now} - (${_now} % 86400)")
add_definitions(-DFIRMWARE_BUILD_EPOCH=${ZEPHCORE_BUILD_EPOCH}u)

# Version string: set once near the top of this file (the release workflow reads
# that line). The per-app `#ifndef FIRMWARE_VERSION` fallbacks only apply to
# builds that bypass this injection.
set(_zc_fw_version "${ZEPHCORE_FIRMWARE_VERSION}")
if(CONFIG_ZEPHCORE_LBT_LOGGING)
    string(APPEND _zc_fw_version "+lbtlog")   # diagnostic build, visible in `ver`
endif()
add_definitions(-DFIRMWARE_VERSION="${_zc_fw_version}")
# Advert tag (CONFIG_ZEPHCORE_ADVERT_TAG) carries minor/patch of a 1.x version.
if(ZEPHCORE_FIRMWARE_VERSION MATCHES "^1\\.([0-9]+)\\.([0-9]+)")
    add_definitions(-DZC_ADVERT_TAG_MINOR=${CMAKE_MATCH_1} -DZC_ADVERT_TAG_PATCH=${CMAKE_MATCH_2})
endif()

add_subdirectory(lib/monocypher)
target_link_libraries(app PRIVATE monocypher)

target_include_directories(app PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/helpers
  ${CMAKE_CURRENT_SOURCE_DIR}/helpers/compat
  ${CMAKE_CURRENT_SOURCE_DIR}/app
  ${CMAKE_CURRENT_SOURCE_DIR}/lib/monocypher
  ${CMAKE_CURRENT_SOURCE_DIR}/adapters/board
  ${CMAKE_CURRENT_SOURCE_DIR}/adapters/clock
  ${CMAKE_CURRENT_SOURCE_DIR}/adapters/datastore
  ${CMAKE_CURRENT_SOURCE_DIR}/adapters/radio
  ${CMAKE_CURRENT_SOURCE_DIR}/adapters/rng
  ${CMAKE_CURRENT_SOURCE_DIR}/adapters/gps
  ${CMAKE_CURRENT_SOURCE_DIR}/adapters/sensors
  ${CMAKE_CURRENT_SOURCE_DIR}/adapters/ble
)

# ========== Core Sources (both roles) ==========
target_sources(app PRIVATE
  src/ContentionTracker.cpp
  src/Dispatcher.cpp
  src/Identity.cpp
  src/Mesh.cpp
  src/Packet.cpp
  src/StaticPoolPacketManager.cpp
  src/Utils.cpp
  adapters/board/ZephyrBoard.cpp
  adapters/board/zephyr_poweroff.c
  adapters/radio/LoRaRadio.cpp
  adapters/radio/CadController.cpp
  adapters/clock/ZephyrMillisecondClock.cpp
  adapters/clock/ZephyrRTCClock.cpp
  adapters/rng/ZephyrRNG.cpp
  adapters/gps/ZephyrGPSManager.cpp
  adapters/gps/gps_power.cpp
  adapters/gps/gps_module_cfg.cpp
  adapters/sensors/ZephyrEnvSensors.cpp
  adapters/sensors/ZephyrSensorManager.cpp
  helpers/AdvertDataHelpers.cpp
  helpers/MeshTimeSync.cpp
  # Captures the reset cause before anything consumes it; every role needs it
  # at boot, so it is never conditional.
  helpers/boot_info.c
  helpers/fatal_reboot.c
  # LED master gate ("set leds on|off"). Always compiled: helpers/ui/ui_common.c
  # only exists in UI builds, but a headless repeater still drives lora-tx-led.
  helpers/led_gate.c
  # Notification-mode gate. Same reason as led_gate: the CLI needs these
  # symbols on boards that compile no buzzer at all.
  helpers/buzzer_gate.c
  # QSPI bring-up probe. Self-stubs unless CONFIG_ZEPHCORE_QSPI_RDID_PROBE.
  helpers/qspi_probe.c
  # TEMPORARY bench instrumentation. Self-stubs unless CONFIG_ZEPHCORE_POWER_DIAG.
  helpers/power_diag.c
  # Storage shared by every role's store (the companion builds
  # ZephyrDataStore, the other three RepeaterDataStore): factory format,
  # power-safe replace and non-logging probes, the identity file, and the
  # prefs byte codecs.
  adapters/datastore/ZephyrFsFormat.c
  adapters/datastore/ZephyrFsUtil.c
  adapters/datastore/IdentityFile.cpp
  adapters/datastore/PrefsFile.cpp
  helpers/PrefsCodec.cpp
  helpers/PrefsJson.cpp
  helpers/ConfigSerializer.cpp
)
if(CONFIG_XTENSA)
  # The layout of the exception frame, for the crash record's pc and lr
  set_source_files_properties(helpers/fatal_reboot.c PROPERTIES
    INCLUDE_DIRECTORIES ${ZEPHYR_BASE}/arch/xtensa/include)
endif()

# Boot-time hardware-RTC auto-discovery (compact raw-I2C). Always compiled so
# the zephcore_rtc_* symbols exist on every board; it self-stubs internally
# when CONFIG_ZEPHCORE_RTC_AUTODISCOVER is off or no zephcore,rtc-i2c node is
# present in DT.
target_sources(app PRIVATE adapters/clock/ZephyrRTCDiscover.c)

# Radiacode over BLE (boards/common/radiacode.conf).
target_sources_ifdef(CONFIG_ZEPHCORE_RADIACODE app PRIVATE
  adapters/sensors/ZephyrRadiacode.c adapters/sensors/radiacode_proto.c)

# SPA06-003 barometer. No upstream Zephyr driver; compiles to nothing when no
# goertek,spa06 node is present.
target_sources_ifdef(CONFIG_ZEPHCORE_GPS_GUARD app PRIVATE helpers/gps_guard.cpp)
target_sources_ifdef(CONFIG_SENSOR app PRIVATE adapters/sensors/spa06.c)

# T1000-E onboard NTC + photocell on the SAADC. Same deal: compiles to nothing
# when no seeed,t1000e-analog node is present.
target_sources_ifdef(CONFIG_SENSOR app PRIVATE adapters/sensors/t1000e_analog.c)

# ========== Battery Curve Selection ==========
# helpers/battery_curve.c is always compiled — it provides battery_curve_lookup()
# and the weak battery_curve_default. A board-specific battery_curve.c is compiled
# alongside it to override the weak symbol with measured cell data.
target_sources(app PRIVATE helpers/battery_curve.c)
zephcore_board_file(_BOARD_BATTERY_CURVE battery_curve.c)
if(_BOARD_BATTERY_CURVE)
  message(STATUS "ZephCore Battery: board-specific curve (${_BOARD_BATTERY_CURVE})")
  target_sources(app PRIVATE "${_BOARD_BATTERY_CURVE}")
else()
  message(STATUS "ZephCore Battery: generic LiPo curve")
endif()

# ========== I2C keypad (boards whose only input is a keyboard) ==========
if(CONFIG_INPUT AND CONFIG_DT_HAS_ZEPHCORE_STC8H_KEYPAD_ENABLED)
  target_sources_ifdef(CONFIG_ZEPHCORE_UI_DISPLAY app PRIVATE
    helpers/input/stc8h_keypad.c)
endif()

# ========== Board-specific startup quirks ==========
# Optional per-board sd_quiesce.c — boards whose SD slot shares the radio's SPI
# bus put any inserted card into SPI idle before the radio driver initialises,
# so it cannot disturb the bus. Registers itself with SYS_INIT; nothing calls
# into it, so it is simply compiled in when the board provides one.
zephcore_board_file(_BOARD_SD_QUIESCE sd_quiesce.c)
if(_BOARD_SD_QUIESCE)
  message(STATUS "ZephCore SD: shared-bus quiesce (${_BOARD_SD_QUIESCE})")
  target_sources(app PRIVATE "${_BOARD_SD_QUIESCE}")
endif()

# Optional per-board board_init.c — boot-time setup of board hardware that has
# no Zephyr driver (e.g. the T-Impulse Plus charger). Registers itself with
# SYS_INIT, so it is simply compiled in when the board provides one.
zephcore_board_file(_BOARD_INIT board_init.c)
if(_BOARD_INIT)
  message(STATUS "ZephCore board init: ${_BOARD_INIT}")
  target_sources(app PRIVATE "${_BOARD_INIT}")
endif()

# ESP32 pre-RF entropy source (bootloader_random).
#
# The ESP32 hardware TRNG (WDEV_RANDOM) is a PRNG that only receives real
# entropy while WiFi or BT is enabled — see drivers/entropy/entropy_esp32.c.
# Identity keygen runs long before any of that (and repeaters/room servers
# never enable RF at all), so sys_csrand_get() contributes nothing there.
#
# Espressif's documented remedy is bootloader_random_enable(), which puts the
# SAR ADC into continuous sampling and mixes its noise into the HWRNG. Its own
# header endorses this exact use: "Can also be called from app code, if true
# random numbers are required without initialized RF subsystem."
# ZephyrRNG::mixIdentitySeed brackets its entropy collection with it.
#
# hal/espressif compiles only part of bootloader_support into app builds (the
# include path is already set up, but not these sources), so pull in the
# per-SoC implementation explicitly. The generic bootloader_random.c is NOT
# needed — it only defines these symbols for the bring-up-bypass stub.
if(CONFIG_SOC_FAMILY_ESPRESSIF_ESP32)
  set(_ESP_BOOTLOADER_RANDOM
      "${ZEPHYR_HAL_ESPRESSIF_MODULE_DIR}/components/bootloader_support/src/bootloader_random_${CONFIG_SOC_SERIES}.c")
  if(EXISTS "${_ESP_BOOTLOADER_RANDOM}")
    message(STATUS "ZephCore RNG: ESP32 pre-RF entropy (${CONFIG_SOC_SERIES})")
    target_sources(app PRIVATE "${_ESP_BOOTLOADER_RANDOM}")
  else()
    message(WARNING
      "ZephCore RNG: no bootloader_random source for ${CONFIG_SOC_SERIES} — "
      "identity keygen has no seeded hardware RNG. Check "
      "hal/espressif components/bootloader_support/src/.")
  endif()
endif()

# ESP32 light sleep (boards/common/pm_esp32.conf): console guards (TX flush
# before sleep, console window) and the wake pins, `powersaving` and `get pm`.
if(CONFIG_SOC_FAMILY_ESPRESSIF_ESP32 AND CONFIG_PM)
  target_sources(app PRIVATE helpers/pm_esp32_console.c helpers/pm_esp32_wake.c)
endif()

# Native-Linux (native_sim) runtime setup: force real-time clock mode so the
# simulated clock tracks wall time (required for the real SX126x radio's
# BUSY/DIO1 timing).  Bakes in the equivalent of the --rt command-line flag.
# The second file is the host side: the flash file's default name.
if(CONFIG_ARCH_POSIX)
  target_sources(app PRIVATE adapters/transport/linux_native_setup.c)
  target_sources(native_simulator INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/adapters/transport/linux_native_flash_file.c)
endif()

# ========== Radio Driver Selection ==========
if(CONFIG_ZEPHCORE_RADIO_LR1110)
  message(STATUS "ZephCore Radio: LR1110 (Zephyr LoRa driver)")
  # Driver + Semtech SDK compiled by Zephyr via patched drivers/lora/lr11xx/
  # (patches/zephyr/ auto-applied at configure time — see patch block above)
  # Only the ZephCore adapter is compiled here.
  target_sources(app PRIVATE
    adapters/radio/radio_ops_lr1110.cpp
  )
elseif(CONFIG_ZEPHCORE_RADIO_LR2021)
  message(STATUS "ZephCore Radio: LR2021 (Zephyr LoRa driver)")
  target_sources(app PRIVATE
    adapters/radio/radio_ops_lr2021.cpp
  )
elseif(CONFIG_ZEPHCORE_RADIO_SX127X)
  message(STATUS "ZephCore Radio: SX127x (Zephyr LoRa Basics Modem driver)")
  target_sources(app PRIVATE
    adapters/radio/radio_ops_sx127x.cpp
  )
else()
  # Default: SX126x via native Zephyr LoRa driver
  message(STATUS "ZephCore Radio: SX126x (native Zephyr driver)")
  target_sources(app PRIVATE
    adapters/radio/radio_ops_sx126x.cpp
  )
endif()

# ========== Role-Specific Sources ==========
# Source order is link order and so affects the image; keep it stable.
if(CONFIG_ZEPHCORE_ROLE_REPEATER OR CONFIG_ZEPHCORE_ROLE_ROOM_SERVER OR CONFIG_ZEPHCORE_ROLE_FORWARDER
   OR CONFIG_ZEPHCORE_ROLE_SENSOR)
  if(CONFIG_ZEPHCORE_ROLE_REPEATER)
    message(STATUS "ZephCore Role: REPEATER")
    target_sources(app PRIVATE
      src/main_repeater.cpp
      app/RepeaterMesh.cpp
      helpers/TwinGuard.cpp
    )
  elseif(CONFIG_ZEPHCORE_ROLE_FORWARDER)
    # Two RepeaterMesh sides on lora0/lora1 (app/ForwarderMesh.h).
    message(STATUS "ZephCore Role: FORWARDER")
    target_sources(app PRIVATE
      src/main_forwarder.cpp
      app/RepeaterMesh.cpp
      app/ForwarderMesh.cpp
      helpers/TwinGuard.cpp
      helpers/ForwarderPolicy.cpp
      helpers/ForwarderRules.cpp
    )
  elseif(CONFIG_ZEPHCORE_ROLE_SENSOR)
    message(STATUS "ZephCore Role: SENSOR")
    target_sources(app PRIVATE
      src/main_sensor.cpp
      app/SensorMesh.cpp
      helpers/sensors/TimeSeriesData.cpp
      helpers/sensors/SensorRules.cpp
    )
  else()
    message(STATUS "ZephCore Role: ROOM SERVER")
    target_sources(app PRIVATE
      src/main_room_server.cpp
      app/RoomServerMesh.cpp
    )
  endif()
  # Shared by both server roles: the composition root (USB CLI, event loop,
  # boot), persistence under /lfs/repeater/, client ACL, region filtering,
  # transport keys, and the text CLI.
  target_sources(app PRIVATE
    src/server_main_common.cpp
    app/LowBattery.cpp
    app/RepeaterDataStore.cpp
    helpers/ClientACL.cpp
    helpers/RegionMap.cpp
    helpers/FwdFilter.cpp
    helpers/TransportKeyStore.cpp
    helpers/compat/SHA256.cpp
    helpers/compat/ZephyrFS.cpp
    helpers/CommonCLI.cpp
    helpers/gps_cli_text.cpp
  )
  # Headless build (e.g. native-Linux SBC): no display/buttons/buzzer, so the
  # real ui_* implementation (helpers/ui-button or helpers/ui-joystick) isn't
  # compiled, but the server mains call ui_* unconditionally — the weak no-op
  # stubs satisfy the link.
  if(NOT CONFIG_ZEPHCORE_UI_DESIGN_BUTTON AND NOT CONFIG_ZEPHCORE_UI_DESIGN_JOYSTICK)
    target_sources(app PRIVATE helpers/ui/ui_headless_stubs.c)
    target_include_directories(app PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/helpers/ui
    )
  endif()
  # Shared USBD CDC ACM init + 1200-baud DFU + DTR event/callback module.
  # ESP32 boards use usb_serial (no UDC/CDC ACM), so skip when not present.
  if(NOT CONFIG_CDC_ACM_SERIAL_INITIALIZE_AT_BOOT AND (CONFIG_USB_CDC_ACM OR CONFIG_USBD_CDC_ACM_CLASS))
    target_sources(app PRIVATE
      adapters/usb/ZephyrUSBCDC.cpp
    )
  endif()
  target_include_directories(app PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/adapters/usb
  )
  if(CONFIG_ZEPHCORE_ROLE_REPEATER)
    if(CONFIG_ZEPHCORE_REPEATER_UPLINK AND CONFIG_MQTT_LIB)
      target_sources(app PRIVATE
        app/RepeaterUplink.cpp
        app/observer_creds.cpp
        adapters/wifi/ZephyrWiFiStation.c
        adapters/mqtt/ZephyrMQTTPublisher.c
      )
      target_include_directories(app PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/adapters/wifi
        ${CMAKE_CURRENT_SOURCE_DIR}/adapters/mqtt
        ${CMAKE_CURRENT_SOURCE_DIR}/app
      )
    elseif(CONFIG_ZEPHCORE_REPEATER_UPLINK)
      message(WARNING "ZephCore repeater uplink requested, but MQTT is disabled in this configuration. Build will exclude uplink runtime.")
    endif()
    target_compile_definitions(app PRIVATE ZEPHCORE_REPEATER=1)
  elseif(CONFIG_ZEPHCORE_ROLE_FORWARDER)
    # Repeater-shaped everywhere outside the role's own files (CLI, UI, USB).
    target_compile_definitions(app PRIVATE ZEPHCORE_REPEATER=1)
  elseif(CONFIG_ZEPHCORE_ROLE_SENSOR)
    # Repeater-shaped outside the role's own files (CLI, UI, USB), as the forwarder.
    target_compile_definitions(app PRIVATE ZEPHCORE_REPEATER=1 ZEPHCORE_SENSOR=1)
  else()
    target_compile_definitions(app PRIVATE ZEPHCORE_ROOM_SERVER=1)
  endif()
elseif(CONFIG_ZEPHCORE_ROLE_OBSERVER)
  message(STATUS "ZephCore Role: OBSERVER")
  target_sources(app PRIVATE
    app/main_observer.cpp
    app/ObserverMesh.cpp
    app/observer_creds.cpp
    app/RepeaterDataStore.cpp
    adapters/wifi/ZephyrWiFiStation.c
    adapters/mqtt/ZephyrMQTTPublisher.c
  )
  target_include_directories(app PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/adapters/wifi
    ${CMAKE_CURRENT_SOURCE_DIR}/adapters/mqtt
    ${CMAKE_CURRENT_SOURCE_DIR}/adapters/usb
    ${CMAKE_CURRENT_SOURCE_DIR}/app
  )
  target_compile_definitions(app PRIVATE ZEPHCORE_OBSERVER=1)
elseif(CONFIG_ZEPHCORE_ROLE_KISS_MODEM)
  message(STATUS "ZephCore Role: KISS MODEM")
  target_sources(app PRIVATE
    src/main_kiss_modem.cpp
    app/KissModem.cpp
    app/RepeaterDataStore.cpp
    adapters/transport/ZephyrUartStream.cpp
  )
  # USBD CDC ACM init + 1200-baud DFU, where the board has the class driver.
  if(NOT CONFIG_CDC_ACM_SERIAL_INITIALIZE_AT_BOOT AND (CONFIG_USB_CDC_ACM OR CONFIG_USBD_CDC_ACM_CLASS))
    target_sources(app PRIVATE adapters/usb/ZephyrUSBCDC.cpp)
  endif()
  target_include_directories(app PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/adapters/usb
  )
else()
  message(STATUS "ZephCore Role: COMPANION")
  target_sources(app PRIVATE
    src/main_companion.cpp
    adapters/datastore/ZephyrDataStore.cpp
    adapters/datastore/ZephyrFsChunks.c
    helpers/BaseChatMesh.cpp
    helpers/TransportKeyStore.cpp
    helpers/compat/SHA256.cpp
    helpers/compat/ZephyrFS.cpp
    helpers/ui/ui_mesh_actions.cpp
    app/CompanionMesh.cpp
    app/VContact.cpp
    app/PowerPolicy.cpp
    # CommonCLI backs the v-contact loopback admin chat (companion_cli_exec in
    # main_companion.cpp), which is NOT gated on the wired-USB stack — so it
    # must be compiled unconditionally. Builds without CONFIG_LOG/COMPANION_USB/
    # COMPANION_SERIAL (e.g. plain ESP32/S3 companions) failed to link otherwise.
    helpers/CommonCLI.cpp
    helpers/gps_cli_text.cpp
  )
  # Companion transports: main_companion.cpp registers every one the build
  # has in upstream's MultiSerialInterface — BLE NUS when there is a
  # controller, TCP (native Linux, WiFi companion), and the wired link below.
  target_sources(app PRIVATE adapters/transport/frame_txq.c)
  if(CONFIG_BT)
    message(STATUS "ZephCore Companion Transport: BLE NUS")
    target_sources(app PRIVATE adapters/ble/ZephyrBLE.cpp)
    if(CONFIG_BT_GATT_SERVICE_CHANGED)
      target_sources(app PRIVATE adapters/ble/ble_gatt_layout.cpp)
    endif()
    if(CONFIG_ZEPHCORE_BLE_DFU)
      target_sources(app PRIVATE adapters/ble/ble_dfu.cpp)
    endif()
  endif()
  if(CONFIG_ZEPHCORE_TRANSPORT_TCP)
    message(STATUS "ZephCore Companion Transport: TCP")
    target_sources(app PRIVATE adapters/transport/TcpCompanionTransport.c)
  endif()
  if(CONFIG_ZEPHCORE_COMPANION_WIFI)
    target_sources(app PRIVATE
      app/CompanionWifi.cpp
      adapters/wifi/ZephyrWiFiStation.c
    )
    target_include_directories(app PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/adapters/wifi
    )
  endif()
  # Headless build (e.g. native Linux): no display/buttons/buzzer source files
  # are compiled, but companion code calls ui_* unconditionally. Weak no-op
  # stubs satisfy the link.
  if(NOT CONFIG_ZEPHCORE_UI_DESIGN_BUTTON AND NOT CONFIG_ZEPHCORE_UI_DESIGN_JOYSTICK)
    target_sources(app PRIVATE helpers/ui/ui_headless_stubs.c)
    target_include_directories(app PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/helpers/ui
    )
  endif()
  target_include_directories(app PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/adapters/transport
  )
  # Wired-companion transport.  Compiled whenever logging is on (USB can
  # double as the log backend), the native-USB companion is enabled, OR the
  # plain-UART companion is enabled — this MUST match the ZEPHCORE_USB_STACK
  # guard in main_companion.cpp (CONFIG_LOG || CONFIG_ZEPHCORE_COMPANION_USB ||
  # CONFIG_ZEPHCORE_COMPANION_SERIAL), otherwise the call sites compile but the
  # implementation is never linked (undefined references).  The shared
  # ZephyrUSBCDC module (USBD lifecycle + DTR) is pulled in only for the native
  # USB CDC backend — the plain-UART backend has no USBD stack.
  if(CONFIG_LOG OR CONFIG_ZEPHCORE_COMPANION_USB OR CONFIG_ZEPHCORE_COMPANION_SERIAL)
    target_sources(app PRIVATE
      adapters/usb/ZephyrCompanionUSB.cpp
    )
    if(NOT CONFIG_CDC_ACM_SERIAL_INITIALIZE_AT_BOOT AND (CONFIG_USB_CDC_ACM OR CONFIG_USBD_CDC_ACM_CLASS))
      target_sources(app PRIVATE
        adapters/usb/ZephyrUSBCDC.cpp
      )
    endif()
  endif()
  target_include_directories(app PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/adapters/usb
  )
  target_compile_definitions(app PRIVATE ZEPHCORE_COMPANION=1)
endif()

# ========== UI Helpers (conditional on Kconfig) ==========
if(CONFIG_ZEPHCORE_UI_MULTI_TAP)
  target_sources(app PRIVATE
    helpers/ui/input_multi_tap.c
  )
endif()

if(CONFIG_ZEPHCORE_UI_BUZZER)
  target_sources(app PRIVATE
    helpers/ui/buzzer.c
    helpers/ui/haptic.c
  )
endif()

if(CONFIG_ZEPHCORE_UI_DISPLAY)
  target_sources(app PRIVATE
    helpers/ui/display.c
    helpers/ui/cfb_font_0608.c
  )
endif()

if(CONFIG_ZEPHCORE_DISPLAY_MONO_TFT)
  target_sources(app PRIVATE
    helpers/ui/display_mono_tft.c
  )
endif()

if(CONFIG_ZEPHCORE_UI_BUTTONS OR CONFIG_ZEPHCORE_UI_BUZZER OR CONFIG_ZEPHCORE_UI_DISPLAY)
  target_sources(app PRIVATE
    helpers/ui/ui_common.c
  )
  target_include_directories(app PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/helpers/ui
  )
  # Every other role needs weak stubs for the companion-only UI mesh actions
  if(NOT CONFIG_ZEPHCORE_ROLE_COMPANION)
    target_sources(app PRIVATE
      helpers/ui/ui_mesh_actions_stubs.c
    )
  endif()
endif()

if(CONFIG_ZEPHCORE_UI_DESIGN_BUTTON)
  target_sources(app PRIVATE
    helpers/ui-button/ui_task.c
    helpers/ui/time_sync.c
  )
  target_include_directories(app PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/helpers/ui-button
  )
endif()

if(CONFIG_ZEPHCORE_UI_DISPLAY AND CONFIG_ZEPHCORE_UI_DESIGN_BUTTON)
  target_sources(app PRIVATE
    helpers/ui-button/ui_pages.c
  )
endif()

if(CONFIG_ZEPHCORE_UI_DISPLAY AND CONFIG_ZEPHCORE_UI_DESIGN_JOYSTICK)
  target_sources(app PRIVATE
    helpers/ui/time_sync.c
    helpers/ui-joystick/joystick_ui_task.cpp
    helpers/ui-joystick/joystick_ui_hooks.cpp
    helpers/ui-joystick/screens/home.cpp
    helpers/ui-joystick/screens/contacts.cpp
    helpers/ui-joystick/screens/repeater_admin.cpp
    helpers/ui/telemetry_text.cpp
    helpers/ui-joystick/screens/messaging.cpp
    helpers/ui-joystick/screens/tools.cpp
    helpers/ui-joystick/screens/system.cpp
    helpers/ui-joystick/screens/input.cpp
  )
  target_include_directories(app PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/helpers/ui-joystick
  )
endif()

if(CONFIG_ZEPHCORE_EASTER_EGG_DOOM)
  target_sources(app PRIVATE
    helpers/ui/doom_game.c
  )
endif()

# ========== WiFi OTA (ESP32 repeater builds) ==========
if(CONFIG_ZEPHCORE_WIFI_OTA)
  message(STATUS "ZephCore WiFi OTA: ENABLED")
  target_sources(app PRIVATE
    adapters/ota/wifi_ota.c
  )
  target_include_directories(app PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/adapters/ota
  )
  # Register per-service HTTP resource iterable section (required by Zephyr HTTP server).
  # Without this, the linker can't find _http_resource_desc_ota_service_list_start/end.
  zephyr_linker_sources(SECTIONS ${CMAKE_CURRENT_SOURCE_DIR}/adapters/ota/sections-rom.ld)
endif()

# ========== BLE OTA (MCUmgr SMP, companion prototype) ==========
if(CONFIG_ZEPHCORE_BLE_OTA)
  message(STATUS "ZephCore BLE OTA: ENABLED")
  target_sources(app PRIVATE adapters/ota/ble_ota.c)
  target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/adapters/ota)
endif()

# ========== GDFU target (GFSK radio update into MCUboot slot1) ==========
if(CONFIG_ZEPHCORE_GDFU)
  message(STATUS "ZephCore GDFU target: ENABLED")
  target_sources(app PRIVATE adapters/ota/gdfu_session.c
    adapters/ota/gdfu_inflate.c adapters/ota/gdfu_target.c)
  target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/adapters/ota)
  # The board's ID in a package's SoftDevice list (0xE000-0xEFFF, no real
  # SoftDevice): the target takes only packages made for its own board, and an
  # nRF52 bootloader refuses them.
  string(MD5 _gdfu_hash "${CONFIG_BOARD}")
  string(SUBSTRING "${_gdfu_hash}" 0 3 _gdfu_hash)
  set(_gdfu_fwid "0xE${_gdfu_hash}")
  set_source_files_properties(adapters/ota/gdfu_target.c
    PROPERTIES COMPILE_DEFINITIONS "ZEPHCORE_GDFU_FWID=${_gdfu_fwid}")
endif()

# ========== Post-build: Generate DFU zip for OTA updates ==========
# This runs after ALL build steps (linking, objcopy) via a custom target
# nRF52 boards with the Adafruit bootloader, and builds with a GDFU target
find_program(ADAFRUIT_NRFUTIL adafruit-nrfutil)
if(ADAFRUIT_NRFUTIL AND ZEPHCORE_PLATFORM STREQUAL "nrf52")
  set(DFU_ZIP "${CMAKE_BINARY_DIR}/zephyr/zephyr.zip")
  set(DFU_HEX "${CMAKE_BINARY_DIR}/zephyr/zephyr.hex")
  add_custom_target(dfu_zip ALL
    COMMAND ${ADAFRUIT_NRFUTIL} dfu genpkg
      --dev-type 0x0052
      --sd-req ${CONFIG_ZEPHCORE_SD_FWID}
      --application ${DFU_HEX}
      ${DFU_ZIP}
    DEPENDS ${DFU_HEX}
    COMMENT "Generating DFU package: zephyr.zip (sd-req=${CONFIG_ZEPHCORE_SD_FWID})"
    VERBATIM
  )
  # Ensure dfu_zip runs after Zephyr's final target generates the hex
  add_dependencies(dfu_zip zephyr_final)
  message(STATUS "DFU zip generation: ENABLED (adafruit-nrfutil found)")
elseif(ADAFRUIT_NRFUTIL AND CONFIG_ZEPHCORE_GDFU)
  # The signed update image, compressed, as a GDFU package: what `start gdfu`
  # receives
  set(GDFU_ZIP "${CMAKE_BINARY_DIR}/zephyr/zephyr.gdfu.zip")
  set(GDFU_BIN "${CMAKE_BINARY_DIR}/zephyr/zephyr.signed.bin")
  set(GDFU_PACKED "${CMAKE_BINARY_DIR}/zephyr/zephyr.gdfu.bin")
  add_custom_target(gdfu_zip ALL
    COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/gdfu_compress.py
      ${GDFU_BIN} ${GDFU_PACKED}
    COMMAND ${ADAFRUIT_NRFUTIL} dfu genpkg
      --dev-type 0x0052
      --sd-req ${_gdfu_fwid}
      --application ${GDFU_PACKED}
      ${GDFU_ZIP}
    COMMENT "Generating GDFU package: zephyr.gdfu.zip (sd-req=${_gdfu_fwid})"
    VERBATIM
  )
  add_dependencies(gdfu_zip zephyr_final)
  message(STATUS "GDFU package generation: ENABLED (adafruit-nrfutil found)")
else()
  message(STATUS "DFU zip generation: DISABLED (adafruit-nrfutil not found)")
endif()
