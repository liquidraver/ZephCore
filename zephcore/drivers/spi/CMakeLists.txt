# SPDX-License-Identifier: MIT

if(NOT CMAKE_HOST_SYSTEM_NAME STREQUAL Linux)
  message(FATAL_ERROR "CONFIG_SPI_NATIVE_LINUX is only available on Linux hosts")
endif()

zephyr_library_named(zephcore_spi_native_linux)
zephyr_library_sources(spi_native_linux.c)
# spi_context.h
zephyr_library_include_directories(${ZEPHYR_BASE}/drivers/spi)

# Host side, built against the host's headers
target_sources(native_simulator INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/spi_native_linux_adapt.c)
