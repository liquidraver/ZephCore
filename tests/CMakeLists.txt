cmake_minimum_required(VERSION 3.20)
project(zephcore_host_tests LANGUAGES C CXX)

option(ZEPHCORE_TEST_SANITIZERS "Enable host address/undefined behavior sanitizers" OFF)
set(PRODUCTION "${CMAKE_CURRENT_LIST_DIR}/../zephcore")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(SX126X_PATCH "${PRODUCTION}/patches/zephyr/0003-lora-sx126x-native.patch")
set(LORA_RADIO_ZC "${PRODUCTION}/patches/zephyr-new/drivers/lora/native/common/lora_radio_zc.c")
set(SX126X_ZC "${PRODUCTION}/patches/zephyr-new/drivers/lora/native/sx126x/sx126x_zc.c")
set(LBM_PATCH "${PRODUCTION}/patches/zephyr/0022-lora-lbm-rx-header-crc.patch")
set(LORA_RADIO_PATCH "${PRODUCTION}/patches/zephyr/0021-lora-radio-hooks.patch")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${SX126X_PATCH}" "${LORA_RADIO_ZC}" "${SX126X_ZC}" "${LBM_PATCH}" "${LORA_RADIO_PATCH}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_sx126x_helpers.py")
execute_process(COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_sx126x_helpers.py"
  "${SX126X_PATCH}" "${CMAKE_CURRENT_BINARY_DIR}/sx126x_helpers.inc"
  "${LORA_RADIO_ZC}" "${CMAKE_CURRENT_BINARY_DIR}/lora_radio_zc.inc"
  "${SX126X_ZC}" "${CMAKE_CURRENT_BINARY_DIR}/sx126x_zc.inc"
  "${LBM_PATCH}" "${CMAKE_CURRENT_BINARY_DIR}/lbm_crc.inc"
  "${CMAKE_CURRENT_BINARY_DIR}/sx126x_stop.inc"
  "${LORA_RADIO_PATCH}" "${CMAKE_CURRENT_BINARY_DIR}/lora_radio_abort.inc"
  "${CMAKE_CURRENT_BINARY_DIR}/sx126x_rx_boost.inc"
  COMMAND_ERROR_IS_FATAL ANY)
set(LR11XX_LORA "${PRODUCTION}/patches/zephyr-new/drivers/lora/lr11xx/lr11xx_lora.c")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${LR11XX_LORA}")
execute_process(COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_functions.py"
  "${LR11XX_LORA}" "${CMAKE_CURRENT_BINARY_DIR}/lr11xx_rx_boost.inc"
  op_is_rx lr11xx_rx_prepare lr11xx_set_rx_boost
  COMMAND_ERROR_IS_FATAL ANY)
set(COMPANION_MESH "${PRODUCTION}/app/CompanionMesh.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${COMPANION_MESH}" "${CMAKE_CURRENT_LIST_DIR}/support/extract_functions.py")
execute_process(COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_functions.py"
  "${COMPANION_MESH}" "${CMAKE_CURRENT_BINARY_DIR}/offline_queue.inc"
  isChannelMessage CompanionMesh::addToOfflineQueue CompanionMesh::peekOfflineMessage
  CompanionMesh::confirmOfflineMessage CompanionMesh::handleCmdSyncNextMessage
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_functions.py"
  "${COMPANION_MESH}" "${CMAKE_CURRENT_BINARY_DIR}/pending_ack.inc"
  CompanionMesh::addPendingAck CompanionMesh::findAndRemoveAck
  CompanionMesh::countMissedAcks CompanionMesh::processAck
  COMMAND_ERROR_IS_FATAL ANY)
set(REPEATER_MESH "${PRODUCTION}/app/RepeaterMesh.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${REPEATER_MESH}")
execute_process(COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_functions.py"
  "${REPEATER_MESH}" "${CMAKE_CURRENT_BINARY_DIR}/neighbours.inc"
  RepeaterMesh::putNeighbour RepeaterMesh::formatNeighborsReply
  COMMAND_ERROR_IS_FATAL ANY)
set(JOYSTICK_UI "${PRODUCTION}/helpers/ui-joystick")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${JOYSTICK_UI}/screens/messaging.cpp"
  "${JOYSTICK_UI}/screens/screen_helpers.h" "${JOYSTICK_UI}/joystick_ui_task.cpp"
  "${JOYSTICK_UI}/screens/repeater_admin.cpp" "${JOYSTICK_UI}/screens/system.cpp")
execute_process(COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_functions.py"
  "${JOYSTICK_UI}/screens/messaging.cpp" "${CMAKE_CURRENT_BINARY_DIR}/joystick_messages.inc"
  UnreadScreen::normalizeUnreadState UnreadScreen::addPreview UnreadScreen::markSentEntryStatus
  UnreadScreen::getContactMsgCount UnreadScreen::getContactMsgAt
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_functions.py"
  "${JOYSTICK_UI}/joystick_ui_task.cpp" "${CMAKE_CURRENT_BINARY_DIR}/joystick_sends.inc"
  JoystickUITask::doPendingSend JoystickUITask::processPendingRetries JoystickUITask::tryMatchPendingAck
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_functions.py"
  "${JOYSTICK_UI}/screens/screen_helpers.h" "${CMAKE_CURRENT_BINARY_DIR}/joystick_helpers.inc"
  formatMessageOrigin gpsSmoothHeading
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_functions.py"
  "${JOYSTICK_UI}/screens/repeater_admin.cpp" "${CMAKE_CURRENT_BINARY_DIR}/joystick_admin.inc"
  RepeaterAdminScreen::handlePasswordKey
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_functions.py"
  "${JOYSTICK_UI}/screens/system.cpp" "${CMAKE_CURRENT_BINARY_DIR}/joystick_time.inc"
  SystemTimeScreen::handleInput
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_functions.py"
  "${COMPANION_MESH}" "${CMAKE_CURRENT_BINARY_DIR}/contact_response.inc"
  CompanionMesh::onContactResponse
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_functions.py"
  "${COMPANION_MESH}" "${CMAKE_CURRENT_BINARY_DIR}/contacts_save.inc"
  CompanionMesh::loop CompanionMesh::markContactsDirty CompanionMesh::contactsSaveDue
  CompanionMesh::flushDirtyContacts CompanionMesh::flushDirtyChannels
  COMMAND_ERROR_IS_FATAL ANY)
set(ZEPHYR_RNG "${PRODUCTION}/adapters/rng/ZephyrRNG.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ZEPHYR_RNG}")
execute_process(COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_functions.py"
  "${ZEPHYR_RNG}" "${CMAKE_CURRENT_BINARY_DIR}/identity_seed.inc"
  distinct_bytes draw_ok ZephyrRNG::mixIdentitySeed
  COMMAND_ERROR_IS_FATAL ANY)
set(COMPANION_USB "${PRODUCTION}/adapters/usb/ZephyrCompanionUSB.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${COMPANION_USB}")
execute_process(COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_LIST_DIR}/support/extract_functions.py"
  "${COMPANION_USB}" "${CMAKE_CURRENT_BINARY_DIR}/wired_session.inc"
  usb_link_update usb_session_begin zephcore_usb_companion_is_connected
  COMMAND_ERROR_IS_FATAL ANY)
add_executable(zephcore_unit
  unit/main.cpp
  unit/packet_tests.cpp
  unit/policy_tests.cpp
  unit/filter_tests.cpp
  ${PRODUCTION}/helpers/FwdFilter.cpp
  unit/forwarder_rules_tests.cpp
  ${PRODUCTION}/helpers/ForwarderRules.cpp
  unit/forwarder_policy_tests.cpp
  ${PRODUCTION}/helpers/ForwarderPolicy.cpp
  unit/low_batt_tests.cpp
  unit/twin_guard_tests.cpp
  ${PRODUCTION}/helpers/TwinGuard.cpp
  support/crc32_ieee.c
  unit/pool_tests.cpp
  unit/contention_tests.cpp
  unit/advert_tests.cpp
  unit/dispatcher_tests.cpp
  unit/identity_tests.cpp
  unit/identity_seed_tests.cpp
  unit/timesync_tests.cpp
  unit/clock_slew_tests.cpp
  unit/helper_tests.cpp
  unit/radio_tests.cpp
  unit/sx126x_heltec_tests.cpp
  unit/sx126x_rx_gate_tests.cpp
  unit/sx126x_stop_tests.cpp
  unit/rx_boost_tests.cpp
  unit/lora_radio_abort_tests.cpp
  unit/sx126x_zc_tests.cpp
  unit/lbm_crc_tests.cpp
  unit/lora_timing_tests.cpp
  unit/prefs_codec_tests.cpp
  unit/prefs_json_tests.cpp
  unit/lpp_tests.cpp
  unit/time_series_tests.cpp
  ${PRODUCTION}/helpers/sensors/TimeSeriesData.cpp
  unit/sensor_rules_tests.cpp
  ${PRODUCTION}/helpers/sensors/SensorRules.cpp
  unit/telemetry_text_tests.cpp
  unit/gps_cli_text_tests.cpp
  unit/gps_guard_tests.cpp
  unit/kiss_modem_tests.cpp
  unit/companion_serial_tests.cpp
  unit/wired_session_tests.cpp
  unit/offline_queue_tests.cpp
  unit/pending_ack_tests.cpp
  unit/neighbour_tests.cpp
  unit/shared_secret_tests.cpp
  unit/joystick_login_tests.cpp
  unit/contacts_save_tests.cpp
  unit/joystick_message_tests.cpp
  unit/joystick_time_tests.cpp
  unit/route_hold_tests.cpp
  unit/chat_contacts_tests.cpp
  unit/client_acl_tests.cpp
  unit/region_map_tests.cpp
  ${PRODUCTION}/helpers/RegionMap.cpp
  ${PRODUCTION}/helpers/TransportKeyStore.cpp
  unit/env_sensor_tests.cpp
  unit/radiacode_tests.cpp
  unit/gdfu_tests.cpp
  ${PRODUCTION}/adapters/ota/gdfu_session.c
  ${PRODUCTION}/adapters/ota/gdfu_inflate.c
  support/fs_atomic_none.cpp
  support/hash_capture.cpp
  support/identity_utils_boundary.cpp
  ${PRODUCTION}/src/Dispatcher.cpp
  ${PRODUCTION}/src/Identity.cpp
  ${PRODUCTION}/lib/monocypher/monocypher.c
  ${PRODUCTION}/lib/monocypher/monocypher-ed25519.c
  ${PRODUCTION}/src/Packet.cpp
  ${PRODUCTION}/src/StaticPoolPacketManager.cpp
  ${PRODUCTION}/src/Mesh.cpp
  ${PRODUCTION}/helpers/BaseChatMesh.cpp
  ${PRODUCTION}/src/ContentionTracker.cpp
  ${PRODUCTION}/helpers/AdvertDataHelpers.cpp
  ${PRODUCTION}/helpers/MeshTimeSync.cpp
  ${PRODUCTION}/helpers/battery_curve.c
  ${PRODUCTION}/adapters/radio/CadController.cpp
  ${PRODUCTION}/helpers/PrefsCodec.cpp
  ${PRODUCTION}/helpers/PrefsJson.cpp
  ${PRODUCTION}/helpers/ConfigSerializer.cpp
  ${PRODUCTION}/helpers/ui/telemetry_text.cpp
  ${PRODUCTION}/helpers/gps_cli_text.cpp
  ${PRODUCTION}/helpers/gps_guard.cpp
  ${PRODUCTION}/helpers/ClientACL.cpp
  ${PRODUCTION}/helpers/compat/ZephyrFS.cpp
  ${PRODUCTION}/app/KissModem.cpp
  ${PRODUCTION}/adapters/sensors/ZephyrEnvSensors.cpp
  ${PRODUCTION}/adapters/sensors/radiacode_proto.c
)
target_compile_features(zephcore_unit PRIVATE cxx_std_17)
target_compile_definitions(zephcore_unit PRIVATE CONFIG_ZEPHCORE_PACKET_LOGGING=0
  CONFIG_ZEPHCORE_UI_DESIGN_JOYSTICK=1 CONFIG_ZEPHCORE_UI_DESIGN_BUTTON=0)
set_source_files_properties(${PRODUCTION}/adapters/sensors/ZephyrEnvSensors.cpp
  PROPERTIES COMPILE_DEFINITIONS "CONFIG_SENSOR=1;CONFIG_PM_DEVICE=1;CONFIG_ZEPHCORE_SENSORS_LOG_LEVEL=0")
target_include_directories(zephcore_unit PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}" support unit ${PRODUCTION} ${PRODUCTION}/include ${PRODUCTION}/helpers ${PRODUCTION}/helpers/compat
  ${PRODUCTION}/lib/monocypher
  ${PRODUCTION}/adapters/radio
  ${PRODUCTION}/adapters/sensors
  ${PRODUCTION}/adapters/ota
  ${PRODUCTION}/patches/zephyr-new/include ${PRODUCTION}/patches/zephyr-new/drivers/lora/lr11xx)
function(zephcore_test_options target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  if(ZEPHCORE_TEST_SANITIZERS)
    if(WIN32 OR MSVC)
      message(FATAL_ERROR "Use the Linux host target for address/undefined sanitizers")
    endif()
    target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    target_link_options(${target} PRIVATE -fsanitize=address,undefined -no-pie)
  endif()
endfunction()
zephcore_test_options(zephcore_unit)

# Storage code on the pinned LittleFS (the west module; CI fetches it at the same revision).
set(LITTLEFS_DIR "${CMAKE_CURRENT_LIST_DIR}/../modules/fs/littlefs" CACHE PATH "littlefs source")
if(EXISTS "${LITTLEFS_DIR}/lfs.c")
  add_executable(zephcore_fs_unit
    unit/main.cpp
    unit/fs_chunks_tests.cpp
    unit/zephyr_fs_tests.cpp
    support/lfs/host_fs.cpp
    ${PRODUCTION}/adapters/datastore/ZephyrFsChunks.c
    ${PRODUCTION}/adapters/datastore/ZephyrFsUtil.c
    ${PRODUCTION}/helpers/compat/ZephyrFS.cpp
    ${LITTLEFS_DIR}/lfs.c
    ${LITTLEFS_DIR}/lfs_util.c
  )
  target_compile_features(zephcore_fs_unit PRIVATE cxx_std_17)
  target_compile_definitions(zephcore_fs_unit PRIVATE LFS_NO_DEBUG LFS_NO_WARN LFS_NO_ERROR)
  target_include_directories(zephcore_fs_unit PRIVATE
    support/lfs support unit ${PRODUCTION} ${PRODUCTION}/adapters/datastore ${PRODUCTION}/helpers/compat ${LITTLEFS_DIR})
  zephcore_test_options(zephcore_fs_unit)
  # Zephyr's littlefs fork uses the Zephyr toolchain's __maybe_unused.
  set_source_files_properties(${LITTLEFS_DIR}/lfs.c ${LITTLEFS_DIR}/lfs_util.c PROPERTIES
    COMPILE_OPTIONS "-w" COMPILE_DEFINITIONS "__maybe_unused=__attribute__((unused))")
else()
  message(WARNING "littlefs not found at ${LITTLEFS_DIR}: zephcore_fs_unit is not built")
endif()
