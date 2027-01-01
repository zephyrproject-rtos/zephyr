/*
 * Copyright (c) 2020 Libre Solar Technologies GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/dac.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/kernel.h>

static inline int z_vrfy_dac_channel_setup(const struct device *dev,
					   const struct dac_channel_cfg *user_channel_cfg)
{
	struct dac_channel_cfg channel_cfg;

	K_OOPS(K_SYSCALL_DRIVER_DAC(dev, channel_setup));
	K_OOPS(k_usermode_from_copy(&channel_cfg,
				(struct dac_channel_cfg *)user_channel_cfg,
				sizeof(struct dac_channel_cfg)));

	return z_impl_dac_channel_setup(dev,
					&channel_cfg);
}
#include <zephyr/syscalls/dac_channel_setup_mrsh.c>

static inline int z_vrfy_dac_write_value(const struct device *dev,
					 uint8_t channel, uint32_t value)
{
	K_OOPS(K_SYSCALL_DRIVER_DAC(dev, write_value));

	return z_impl_dac_write_value(dev, channel,
				      value);
}
#include <zephyr/syscalls/dac_write_value_mrsh.c>

static inline int z_vrfy_dac_read_value(const struct device *dev, uint8_t channel, uint32_t *value)
{
	uint32_t val = 0U;
	int ret;

	/* read_value is optional, the implementation returns -ENOSYS if absent */
	K_OOPS(K_SYSCALL_OBJ(dev, K_OBJ_DRIVER_DAC));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(value, sizeof(*value)));

	ret = z_impl_dac_read_value(dev, channel, &val);
	if (ret == 0) {
		K_OOPS(k_usermode_to_copy(value, &val, sizeof(val)));
	}

	return ret;
}
#include <zephyr/syscalls/dac_read_value_mrsh.c>
