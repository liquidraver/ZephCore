# SPDX-License-Identifier: MIT

# lora_radio_zc.h and sx126x_zc.h are included by Zephyr's sx126x driver (patch 0003)
zephyr_include_directories(.)

if(CONFIG_LORA_NATIVE_RADIO)
  # The ZephCore operations on Zephyr's shared lora_radio.c, and the SX126x's part
  zephyr_library_named(zephcore_lora_radio)
  zephyr_library_sources(lora_radio_zc.c)
  zephyr_library_sources_ifdef(CONFIG_LORA_SX126X_NATIVE sx126x_zc.c)
  zephyr_library_include_directories(
    ${ZEPHYR_BASE}/drivers/lora/native/common
    ${ZEPHYR_BASE}/drivers/lora/native/sx126x
  )
endif()

add_subdirectory_ifdef(CONFIG_LORA_LR11XX lr11xx)
add_subdirectory_ifdef(CONFIG_LORA_LR20XX lr20xx)
