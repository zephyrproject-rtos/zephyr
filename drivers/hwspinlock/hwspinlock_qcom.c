/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Qualcomm hardware spinlocks, provided by the TCSR mutex block and shared
 * with the other processors of the SoC. Each lock is a single register. To
 * take a lock, a processor writes its own ID and reads the register back. If
 * it reads its own ID, it owns the lock. Writing 0 releases it.
 */

#define DT_DRV_COMPAT qcom_tcsr_mutex

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/hwspinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(hwspinlock_qcom, CONFIG_HWSPINLOCK_LOG_LEVEL);

/* Lock register value when no processor holds the lock */
#define HWSPINLOCK_QCOM_FREE 0U

struct hwspinlock_qcom_config {
	struct hwspinlock_driver_config common;
	DEVICE_MMIO_NAMED_ROM(base);
	uint32_t stride;
	uint32_t proc_id;
};

struct hwspinlock_qcom_data {
	DEVICE_MMIO_NAMED_RAM(base);
};

/* The DEVICE_MMIO_NAMED_* macros expect these two */
#define DEV_CFG(dev)  ((const struct hwspinlock_qcom_config *)(dev)->config)
#define DEV_DATA(dev) ((struct hwspinlock_qcom_data *)(dev)->data)

static mm_reg_t hwspinlock_qcom_reg(const struct device *dev, uint32_t id)
{
	const struct hwspinlock_qcom_config *cfg = dev->config;

	return DEVICE_MMIO_NAMED_GET(dev, base) + id * cfg->stride;
}

static int hwspinlock_qcom_trylock(const struct device *dev, uint32_t id)
{
	const struct hwspinlock_qcom_config *cfg = dev->config;
	mm_reg_t reg = hwspinlock_qcom_reg(dev, id);

	sys_write32(cfg->proc_id, reg);

	return sys_read32(reg) == cfg->proc_id ? 0 : -EBUSY;
}

static void hwspinlock_qcom_lock(const struct device *dev, uint32_t id)
{
	while (hwspinlock_qcom_trylock(dev, id) != 0) {
		arch_spin_relax();
	}
}

static void hwspinlock_qcom_unlock(const struct device *dev, uint32_t id)
{
	const struct hwspinlock_qcom_config *cfg = dev->config;
	mm_reg_t reg = hwspinlock_qcom_reg(dev, id);
	uint32_t owner = sys_read32(reg);

	/* Never release a lock another processor holds */
	if (owner != cfg->proc_id) {
		LOG_ERR("lock %u held by %u, not %u", id, owner, cfg->proc_id);
		return;
	}

	sys_write32(HWSPINLOCK_QCOM_FREE, reg);
}

static int hwspinlock_qcom_init(const struct device *dev)
{
	DEVICE_MMIO_NAMED_MAP(dev, base, K_MEM_CACHE_NONE);

	return 0;
}

static DEVICE_API(hwspinlock, hwspinlock_qcom_api) = {
	.trylock = hwspinlock_qcom_trylock,
	.lock = hwspinlock_qcom_lock,
	.unlock = hwspinlock_qcom_unlock,
};

#define HWSPINLOCK_QCOM_INIT(n)                                                                    \
	BUILD_ASSERT(DT_INST_PROP(n, num_locks) * DT_INST_PROP(n, stride) <= DT_INST_REG_SIZE(n)); \
	BUILD_ASSERT(DT_INST_PROP(n, proc_id) != HWSPINLOCK_QCOM_FREE);                            \
	HWSPINLOCK_SPINLOCK_ARRAY_DT_INST_DEFINE(n);                                               \
	static struct hwspinlock_qcom_data hwspinlock_qcom_data_##n;                               \
	static const struct hwspinlock_qcom_config hwspinlock_qcom_config_##n = {                  \
		.common = HWSPINLOCK_COMMON_CONFIG_FROM_DT_INST(n),                                \
		DEVICE_MMIO_NAMED_ROM_INIT(base, DT_DRV_INST(n)),                                  \
		.stride = DT_INST_PROP(n, stride),                                                 \
		.proc_id = DT_INST_PROP(n, proc_id),                                               \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, hwspinlock_qcom_init, NULL, &hwspinlock_qcom_data_##n,            \
			      &hwspinlock_qcom_config_##n, PRE_KERNEL_1,                           \
			      CONFIG_HWSPINLOCK_INIT_PRIORITY, &hwspinlock_qcom_api);

DT_INST_FOREACH_STATUS_OKAY(HWSPINLOCK_QCOM_INIT)
