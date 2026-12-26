/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_xecc

#include <inttypes.h>
#include <limits.h>
#include <zephyr/device.h>
#include <zephyr/drivers/edac.h>
#include <zephyr/dt-bindings/memory-attr/memory-attr-arm.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <fsl_xecc.h>

LOG_MODULE_REGISTER(edac_nxp_xecc, CONFIG_EDAC_LOG_LEVEL);

/* XECC_ENABLE is bit 3 in the RT1176 OCOTP shadow register at offset 0x840. */
#define XECC_ENABLE_FUSE_WORD 4U
#define XECC_ENABLE_FUSE_MASK BIT(3)

struct edac_nxp_xecc_config {
	XECC_Type *base;
	const struct device *sdram;
	uintptr_t start;
	uintptr_t end;
	void (*irq_config)(void);
};

struct edac_nxp_xecc_data {
	struct k_spinlock lock;
	edac_notify_callback_f notify;
	uint32_t last_error_addr;
	int correctable;
	int uncorrectable;
};

static int edac_nxp_xecc_log_get(const struct device *dev, uint64_t *value)
{
	struct edac_nxp_xecc_data *data = dev->data;

	if (value == NULL) {
		LOG_ERR("%s: missing ECC log output", dev->name);
		return -EINVAL;
	}

	K_SPINLOCK(&data->lock) {
		*value = data->last_error_addr;
	}

	return 0;
}

static int edac_nxp_xecc_log_clear(const struct device *dev)
{
	struct edac_nxp_xecc_data *data = dev->data;

	K_SPINLOCK(&data->lock) {
		data->last_error_addr = 0U;
	}

	return 0;
}

static int edac_nxp_xecc_errors_cor_get(const struct device *dev)
{
	struct edac_nxp_xecc_data *data = dev->data;
	int count;

	K_SPINLOCK(&data->lock) {
		count = data->correctable;
	}

	return count;
}

static int edac_nxp_xecc_errors_uc_get(const struct device *dev)
{
	struct edac_nxp_xecc_data *data = dev->data;
	int count;

	K_SPINLOCK(&data->lock) {
		count = data->uncorrectable;
	}

	return count;
}

static int edac_nxp_xecc_notify_cb_set(const struct device *dev, edac_notify_callback_f cb)
{
	struct edac_nxp_xecc_data *data = dev->data;

	K_SPINLOCK(&data->lock) {
		data->notify = cb;
	}

	return 0;
}

static void edac_nxp_xecc_isr(const struct device *dev)
{
	const struct edac_nxp_xecc_config *config = dev->config;
	struct edac_nxp_xecc_data *data = dev->data;
	edac_notify_callback_f notify;
	uint32_t addr;
	uint32_t errors = 0U;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t flags = XECC_GetStatusFlags(config->base);

	if (flags == 0U) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	if ((flags & kXECC_SingleErrorInterruptFlag) != 0U) {
		xecc_single_error_info_t info;

		XECC_GetSingleErrorInfo(config->base, &info);
		data->last_error_addr = info.singleErrorAddress;
		if (data->correctable < INT_MAX) {
			data->correctable++;
		}
		errors |= EDAC_ERROR_TYPE_DRAM_COR;
	}

	if ((flags & kXECC_MultiErrorInterruptFlag) != 0U) {
		xecc_multi_error_info_t info;

		XECC_GetMultiErrorInfo(config->base, &info);
		data->last_error_addr = info.multiErrorAddress;
		if (data->uncorrectable < INT_MAX) {
			data->uncorrectable++;
		}
		errors |= EDAC_ERROR_TYPE_DRAM_UC;
	}

	XECC_ClearStatusFlags(config->base, flags);
	barrier_dsync_fence_full();
	addr = data->last_error_addr;
	notify = data->notify;
	k_spin_unlock(&data->lock, key);

	if ((errors & EDAC_ERROR_TYPE_DRAM_UC) != 0U) {
		LOG_ERR("%s: uncorrectable SDRAM error at 0x%08" PRIx32, dev->name, addr);
	} else {
		LOG_WRN("%s: corrected SDRAM error at 0x%08" PRIx32, dev->name, addr);
	}

	if (notify != NULL) {
		notify(dev, &errors);
	}
}

static int edac_nxp_xecc_init(const struct device *dev)
{
	const struct edac_nxp_xecc_config *config = dev->config;
	const xecc_config_t xecc_config = {
		.enableXECC = true,
		.enableWriteECC = true,
		.Region0BaseAddress = config->start,
		.Region0EndAddress = config->end,
	};

	if ((OCOTP->FUSEN[XECC_ENABLE_FUSE_WORD].FUSE & XECC_ENABLE_FUSE_MASK) == 0U) {
		LOG_ERR("%s: XECC_ENABLE eFuse is not set", dev->name);
		return -ENODEV;
	}

	if (!device_is_ready(config->sdram)) {
		LOG_ERR("%s: SEMC SDRAM is not ready", dev->name);
		return -ENODEV;
	}

	XECC_Deinit(config->base);
	config->base->ERR_DATA_INJ = 0U;
	config->base->ERR_ECC_INJ = 0U;
	XECC_Init(config->base, &xecc_config);

	/* Seed the check bits with full-word writes before enabling ECC reads. */
	for (uintptr_t addr = config->start; addr < config->end; addr += sizeof(uint32_t)) {
		sys_write32(0U, addr);
	}

	barrier_dsync_fence_full();
	XECC_ReadECCEnable(config->base, true);
	barrier_dsync_fence_full();

	config->irq_config();
	XECC_EnableInterrupts(config->base, kXECC_AllInterruptsEnable);

	return 0;
}

static DEVICE_API(edac, edac_nxp_xecc_api) = {
	.ecc_error_log_get = edac_nxp_xecc_log_get,
	.ecc_error_log_clear = edac_nxp_xecc_log_clear,
	.errors_cor_get = edac_nxp_xecc_errors_cor_get,
	.errors_uc_get = edac_nxp_xecc_errors_uc_get,
	.notify_cb_set = edac_nxp_xecc_notify_cb_set,
};

#define XECC_REGION(n)       DT_INST_PHANDLE(n, memory_region)
#define XECC_REGION_START(n) DT_REG_ADDR(XECC_REGION(n))
#define XECC_REGION_SIZE(n)  DT_REG_SIZE(XECC_REGION(n))
#define XECC_REGION_END(n)   (XECC_REGION_START(n) + XECC_REGION_SIZE(n))
#define XECC_SDRAM(n)        DT_INST_PHANDLE(n, nxp_sdram)
#define XECC_SDRAM_START(n)  DT_REG_ADDR(XECC_SDRAM(n))
#define XECC_SDRAM_END(n)    (XECC_SDRAM_START(n) + DT_REG_SIZE(XECC_SDRAM(n)))
#define XECC_SYSTEM_RAM      DT_CHOSEN(zephyr_sram)

#define EDAC_NXP_XECC_INIT(n)                                                                      \
	BUILD_ASSERT(DT_NODE_HAS_COMPAT(XECC_SDRAM(n), nxp_semc_sdram) &&                          \
			     DT_NODE_HAS_STATUS_OKAY(XECC_SDRAM(n)),                               \
		     "XECC requires an enabled SEMC SDRAM device");                                \
	BUILD_ASSERT(XECC_REGION_SIZE(n) >= KB(4) && IS_POWER_OF_TWO(XECC_REGION_SIZE(n)) &&       \
			     (XECC_REGION_START(n) & (XECC_REGION_SIZE(n) - 1U)) == 0,             \
		     "XECC region size must be a power of two >= 4 KiB and base must be aligned"); \
	BUILD_ASSERT(XECC_REGION_SIZE(n) <= UINT32_MAX - XECC_REGION_START(n) &&                   \
			     XECC_REGION_START(n) >= XECC_SDRAM_START(n) &&                        \
			     XECC_REGION_END(n) <= XECC_SDRAM_END(n),                              \
		     "XECC region must be contained in SDRAM");                                    \
	BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(XECC_REGION(n)) &&                                    \
			     DT_MEM_ARM_GET(DT_PROP_OR(XECC_REGION(n), zephyr_memory_attr, 0)) ==  \
				     DT_MEM_ARM_MPU_RAM_NOCACHE,                                   \
		     "XECC region must be enabled and non-cacheable");                             \
	BUILD_ASSERT(DT_REG_ADDR(XECC_SYSTEM_RAM) >= XECC_SDRAM_END(n) ||                          \
			     DT_REG_ADDR(XECC_SYSTEM_RAM) + DT_REG_SIZE(XECC_SYSTEM_RAM) <=        \
				     XECC_SDRAM_START(n),                                          \
		     "System RAM must not overlap XECC SDRAM");                                    \
	static void edac_nxp_xecc_irq_config_##n(void)                                             \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN_BY_NAME(n, correctable),                                  \
			    DT_INST_IRQ_BY_NAME(n, correctable, priority), edac_nxp_xecc_isr,      \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		IRQ_CONNECT(DT_INST_IRQN_BY_NAME(n, uncorrectable),                                \
			    DT_INST_IRQ_BY_NAME(n, uncorrectable, priority), edac_nxp_xecc_isr,    \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN_BY_NAME(n, correctable));                                  \
		irq_enable(DT_INST_IRQN_BY_NAME(n, uncorrectable));                                \
	}                                                                                          \
	static const struct edac_nxp_xecc_config edac_nxp_xecc_config_##n = {                      \
		.base = (XECC_Type *)DT_INST_REG_ADDR(n),                                          \
		.sdram = DEVICE_DT_GET(XECC_SDRAM(n)),                                             \
		.start = XECC_REGION_START(n),                                                     \
		.end = XECC_REGION_END(n),                                                         \
		.irq_config = edac_nxp_xecc_irq_config_##n,                                        \
	};                                                                                         \
	static struct edac_nxp_xecc_data edac_nxp_xecc_data_##n;                                   \
	DEVICE_DT_INST_DEFINE(n, edac_nxp_xecc_init, NULL, &edac_nxp_xecc_data_##n,                \
			      &edac_nxp_xecc_config_##n, POST_KERNEL, CONFIG_MEMC_INIT_PRIORITY,   \
			      &edac_nxp_xecc_api);

DT_INST_FOREACH_STATUS_OKAY(EDAC_NXP_XECC_INIT)
