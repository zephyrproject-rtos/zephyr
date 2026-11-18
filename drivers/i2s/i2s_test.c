/*
 * Copyright (c) 2024 TOKITA Hiroshi
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT vnd_i2s

#include <zephyr/kernel.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/drivers/i2s/fallback.h>

struct vnd_i2s_cfg {
	struct i2s_fallback *fallback;
};

static int vnd_i2s_configure(const struct device *dev, enum i2s_dir dir,
			     const struct i2s_config *i2s_cfg)
{
	return -ENOTSUP;
}

static const struct i2s_config *vnd_i2s_config_get(const struct device *dev, enum i2s_dir dir)
{
	return NULL;
}

static int vnd_i2s_trigger(const struct device *dev, enum i2s_dir dir, enum i2s_trigger_cmd cmd)
{
	return -ENOTSUP;
}

static int vnd_i2s_read(const struct device *dev, void **mem_block, size_t *size)
{
	return -ENOTSUP;
}

static int vnd_i2s_write(const struct device *dev, void *mem_block, size_t size)
{
	return -ENOTSUP;
}

#if CONFIG_I2S_RTIO
static void vnd_i2s_iodev_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct vnd_i2s_cfg *cfg = dev->config;

	i2s_fallback_iodev_submit(cfg->fallback, iodev_sqe);
}

static void vnd_i2s_iodev_cancel(const struct device *dev)
{
	const struct vnd_i2s_cfg *cfg = dev->config;

	i2s_fallback_iodev_cancel(cfg->fallback);
}
#endif

static DEVICE_API(i2s, vnd_i2s_driver_api) = {
	.configure = vnd_i2s_configure,
	.config_get = vnd_i2s_config_get,
	.trigger = vnd_i2s_trigger,
	.read = vnd_i2s_read,
	.write = vnd_i2s_write,
#if CONFIG_I2S_RTIO
	.iodev_submit = vnd_i2s_iodev_submit,
	.iodev_cancel = vnd_i2s_iodev_cancel,
#endif
};

static int vnd_i2s_init(const struct device *dev)
{
	const struct vnd_i2s_cfg *cfg = dev->config;

	i2s_fallback_init(cfg->fallback, dev);
	return 0;
}

#define VND_I2S_INIT(index)                                                                        \
	I2S_FALLBACK_DEFINE(fallback##index, 4);                                                   \
	static const struct vnd_i2s_cfg vnd_i2s_cfg_##index = {                                    \
		.fallback = &fallback##index,                                                      \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(index, &vnd_i2s_init, NULL, NULL, &vnd_i2s_cfg_##index, POST_KERNEL, \
			      CONFIG_I2S_INIT_PRIORITY, &vnd_i2s_driver_api);

DT_INST_FOREACH_STATUS_OKAY(VND_I2S_INIT)
