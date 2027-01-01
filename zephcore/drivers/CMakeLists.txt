# SPDX-License-Identifier: MIT

# Public driver headers: <zephyr/drivers/lora/sx126x_ext.h> and the like
zephyr_include_directories(${ZEPHYR_CURRENT_MODULE_DIR}/include)

add_subdirectory_ifdef(CONFIG_LORA lora)
add_subdirectory_ifdef(CONFIG_SPI_NATIVE_LINUX spi)
add_subdirectory_ifdef(CONFIG_GPIO_NATIVE_LINUX gpio)
add_subdirectory_ifdef(CONFIG_ENTROPY_NATIVE_LINUX entropy)
