/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/pmbus.h>
#include <zephyr/internal/syscall_handler.h>

static inline int z_vrfy_pmbus_read_byte(const struct device *dev, uint16_t addr, uint8_t page,
					 uint8_t cmd, uint8_t *val)
{
	K_OOPS(K_SYSCALL_DRIVER_PMBUS(dev, read_byte));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(val, sizeof(*val)));

	return z_impl_pmbus_read_byte(dev, addr, page, cmd, val);
}
#include <zephyr/syscalls/pmbus_read_byte_mrsh.c>

static inline int z_vrfy_pmbus_read_word(const struct device *dev, uint16_t addr, uint8_t page,
					 uint8_t cmd, uint16_t *val)
{
	K_OOPS(K_SYSCALL_DRIVER_PMBUS(dev, read_word));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(val, sizeof(*val)));

	return z_impl_pmbus_read_word(dev, addr, page, cmd, val);
}
#include <zephyr/syscalls/pmbus_read_word_mrsh.c>

static inline int z_vrfy_pmbus_send_byte(const struct device *dev, uint16_t addr, uint8_t page,
					 uint8_t cmd)
{
	K_OOPS(K_SYSCALL_DRIVER_PMBUS(dev, send_byte));

	return z_impl_pmbus_send_byte(dev, addr, page, cmd);
}
#include <zephyr/syscalls/pmbus_send_byte_mrsh.c>

static inline int z_vrfy_pmbus_write_byte(const struct device *dev, uint16_t addr, uint8_t page,
					  uint8_t cmd, uint8_t val)
{
	K_OOPS(K_SYSCALL_DRIVER_PMBUS(dev, write_byte));

	return z_impl_pmbus_write_byte(dev, addr, page, cmd, val);
}
#include <zephyr/syscalls/pmbus_write_byte_mrsh.c>

static inline int z_vrfy_pmbus_write_word(const struct device *dev, uint16_t addr, uint8_t page,
					  uint8_t cmd, uint16_t val)
{
	K_OOPS(K_SYSCALL_DRIVER_PMBUS(dev, write_word));

	return z_impl_pmbus_write_word(dev, addr, page, cmd, val);
}
#include <zephyr/syscalls/pmbus_write_word_mrsh.c>
