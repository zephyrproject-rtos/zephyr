# SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
#
# SPDX-License-Identifier: Apache-2.0

zephyr_syscall_header(${ZEPHYR_BASE}/include/zephyr/drivers/pmbus.h)

zephyr_library()

zephyr_library_sources(pmbus_format.c pmbus_utils.c)
zephyr_library_sources_ifdef(CONFIG_USERSPACE pmbus_handlers.c)

# zephyr-keep-sorted-start
zephyr_library_sources_ifdef(CONFIG_PMBUS_GENERIC pmbus.c)
# zephyr-keep-sorted-stop
