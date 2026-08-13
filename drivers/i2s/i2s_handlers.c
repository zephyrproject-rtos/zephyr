/*
 * Copyright (c) 2018 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/drivers/i2s.h>


static inline int z_vrfy_i2s_configure(const struct device *dev,
				       enum i2s_dir dir,
				       const struct i2s_config *cfg_ptr)
{
	struct i2s_config config;
	int ret = -EINVAL;

	if (K_SYSCALL_DRIVER_I2S(dev, configure)) {
		goto out;
	}

	K_OOPS(k_usermode_from_copy(&config, (const void *)cfg_ptr,
				sizeof(struct i2s_config)));

	/* When frame_clk_freq is 0, the stream is being disabled/unconfigured
	 * and other config fields are not used, so skip validation. Clear the
	 * memory slab so that an unvalidated pointer is never handed to a
	 * driver that does not special-case this.
	 */
	if (config.frame_clk_freq == 0U) {
		config.mem_slab = NULL;
		config.block_size = 0;
		goto do_configure;
	}

	/* Check that the k_mem_slab provided is a valid pointer and that
	 * the caller has permission on it.
	 *
	 * The slab pointer is copied into the driver's stream state and is
	 * dereferenced by i2s_buf_write()/i2s_buf_read() and by driver DMA
	 * callbacks long after this call returns, so it must not be an object
	 * which user mode can free. See K_SYSCALL_OBJ_STATIC().
	 */
	if (K_SYSCALL_OBJ_STATIC(config.mem_slab, K_OBJ_MEM_SLAB)) {
		goto out;
	}

	/* Ensure that the k_mem_slab's slabs are large enough for the
	 * specified block size
	 */
	if (config.block_size > config.mem_slab->info.block_size) {
		goto out;
	}

do_configure:
	ret = z_impl_i2s_configure(dev, dir, &config);
out:
	return ret;
}
#include <zephyr/syscalls/i2s_configure_mrsh.c>

static inline int z_vrfy_i2s_buf_read(const struct device *dev,
				      void *buf, size_t *size)
{
	void *mem_block;
	size_t data_size;
	int ret;

	K_OOPS(K_SYSCALL_DRIVER_I2S(dev, read));

	ret = i2s_read(dev, &mem_block, &data_size);

	if (!ret) {
		const struct i2s_config *rx_cfg;
		int copy_success;

		/* Presumed to be configured otherwise the i2s_read() call
		 * would have failed.
		 */
		rx_cfg = i2s_config_get(dev, I2S_DIR_RX);

		copy_success = k_usermode_to_copy(buf, mem_block, data_size);

		k_mem_slab_free(rx_cfg->mem_slab, mem_block);
		K_OOPS(copy_success);
		K_OOPS(k_usermode_to_copy((void *)size, &data_size,
				      sizeof(data_size)));
	}

	return ret;
}
#include <zephyr/syscalls/i2s_buf_read_mrsh.c>

static inline int z_vrfy_i2s_buf_write(const struct device *dev,
				       void *buf, size_t size)
{
	int ret;
	const struct i2s_config *tx_cfg;
	void *mem_block;

	K_OOPS(K_SYSCALL_DRIVER_I2S(dev, write));
	tx_cfg = i2s_config_get(dev, I2S_DIR_TX);
	if (!tx_cfg) {
		return -EIO;
	}

	if (size > tx_cfg->block_size) {
		return -EINVAL;
	}

	ret = k_mem_slab_alloc(tx_cfg->mem_slab, &mem_block,
			       SYS_TIMEOUT_MS(tx_cfg->timeout));
	if (ret < 0) {
		return ret;
	}

	ret = k_usermode_from_copy(mem_block, buf, size);
	if (ret) {
		k_mem_slab_free(tx_cfg->mem_slab, mem_block);
		K_OOPS(ret);
	}

	ret = i2s_write(dev, mem_block, size);
	if (ret != 0) {
		k_mem_slab_free(tx_cfg->mem_slab, mem_block);
	}

	return ret;
}
#include <zephyr/syscalls/i2s_buf_write_mrsh.c>

static inline int z_vrfy_i2s_trigger(const struct device *dev,
				     enum i2s_dir dir,
				     enum i2s_trigger_cmd cmd)
{
	K_OOPS(K_SYSCALL_DRIVER_I2S(dev, trigger));

	return z_impl_i2s_trigger(dev, dir, cmd);
}
#include <zephyr/syscalls/i2s_trigger_mrsh.c>

static inline enum i2s_state z_vrfy_i2s_get_state(const struct device *dev, enum i2s_dir dir)
{
	K_OOPS(K_SYSCALL_OBJ(dev, K_OBJ_DRIVER_I2S));
	return z_impl_i2s_get_state(dev, dir);
}
#include <zephyr/syscalls/i2s_get_state_mrsh.c>

#if CONFIG_I2S_RTIO

int z_vrfy_i2s_configure_iodev(const struct rtio_iodev *i2s_iodev,
			       const struct i2s_iodev_config *config)
{
	struct i2s_iodev_config config_copy;

	K_OOPS(K_SYSCALL_OBJ(i2s_iodev, K_OBJ_RTIO_IODEV));
	K_OOPS(k_usermode_from_copy(&config_copy, config, sizeof(config_copy)));
	return z_impl_i2s_configure_iodev(i2s_iodev, config);
}
#include <zephyr/syscalls/i2s_configure_iodev_mrsh.c>

void z_vrfy_i2s_get_config_iodev(const struct rtio_iodev *i2s_iodev,
				 struct i2s_iodev_config *config)
{
	K_OOPS(K_SYSCALL_OBJ(i2s_iodev, K_OBJ_RTIO_IODEV));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(config, sizeof(struct i2s_iodev_config)));
	z_impl_i2s_get_config_iodev(i2s_iodev, config);
}
#include <zephyr/syscalls/i2s_get_config_iodev_mrsh.c>

#endif /* CONFIG_I2S_RTIO */
