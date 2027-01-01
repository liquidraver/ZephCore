# SPDX-License-Identifier: MIT

if(NOT CMAKE_HOST_SYSTEM_NAME STREQUAL Linux)
  message(FATAL_ERROR "CONFIG_GPIO_NATIVE_LINUX is only available on Linux hosts")
endif()

zephyr_library_named(zephcore_gpio_native_linux)
zephyr_library_sources(gpio_native_linux.c)

# Host side, built against the host's headers
target_sources(native_simulator INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/gpio_native_linux_adapt.c)
