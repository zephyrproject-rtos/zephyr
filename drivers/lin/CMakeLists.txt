# SPDX-License-Identifier: Apache-2.0

zephyr_syscall_header(${ZEPHYR_BASE}/include/zephyr/drivers/lin.h)

zephyr_library()

# LIN subsystem common files
# zephyr-keep-sorted-start
zephyr_library_sources_ifdef(CONFIG_USERSPACE lin_handlers.c)
# zephyr-keep-sorted-stop

# LIN subsystem driver files
# zephyr-keep-sorted-start
add_subdirectory(renesas/ra)
zephyr_library_sources_ifdef(CONFIG_LIN_STM32 lin_stm32.c)
# zephyr-keep-sorted-stop

add_subdirectory(transceiver)
